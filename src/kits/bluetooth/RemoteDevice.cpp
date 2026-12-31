/*
 * Copyright 2008 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * Copyright 2008 Mika Lindqvist, monni1995_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include <bluetooth/DeviceClass.h>
#include <bluetooth/DiscoveryAgent.h>
#include <bluetooth/DiscoveryListener.h>
#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/LocalDevice.h>
#include <bluetooth/RemoteDevice.h>

#include <bluetooth/HCI/btHCI_command.h>
#include <bluetooth/HCI/btHCI_event.h>

#include <bluetooth/debug.h>
#include <bluetooth/bluetooth_error.h>

#include <Catalog.h>
#include <bluetoothserver_p.h>
#include <CommandManager.h>
#include <Locale.h>

#include "KitSupport.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "RemoteDevice"


namespace Bluetooth {

bool
RemoteDevice::IsTrustedDevice(void)
{
	CALLED();
	return true;
}


BObjectList<RemoteDevice>
RemoteDevice::GetRemoteDevices(LocalDevice* localDevice)
{
	BObjectList<RemoteDevice> rdList;

	if (localDevice == NULL)
		return rdList;

	BMessage devices;
	BMessage requestRemoteDevices(BT_MSG_GET_REMOTE_DEVICES);
	requestRemoteDevices.AddInt32("hci_id", localDevice->ID());
	if (BMessenger(BLUETOOTH_SIGNATURE).SendMessage(&requestRemoteDevices,
		&devices) != B_OK)
		return rdList;

	BMessage device;
	for (int32 i = 0; devices.FindMessage("remote", i, &device) == B_OK; i++) {
		bdaddr_t* bdaddr;
		uint8* class_of_device;
		ssize_t size;

		device.FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &size);
		device.FindData("class_of_device", B_ANY_TYPE, (const void**)&class_of_device, &size);
		RemoteDevice* rd = new RemoteDevice(*bdaddr, class_of_device);

		rd->fDiscovererLocalDevice = localDevice;
		device.FindString("name", &rd->fFriendlyName);
		device.FindUInt16("clock_offset", &rd->fClockOffset);
		device.FindUInt8("pscan_rep_mode", &rd->fPageRepetitionMode);

		// an LE device carries its address type; a classic one has none
		uint8 addressType;
		if (device.FindUInt8("address_type", &addressType) == B_OK)
			rd->fAddressType = addressType;

		rdList.AddItem(rd);
	}

	return rdList;
}


RemoteDevice*
RemoteDevice::ParseRemoteDevice(LocalDevice* localDevice, BMessage* message)
{
	bdaddr_t* bdaddr;
	uint8* class_of_device;
	ssize_t size;

	message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &size);
	message->FindData("class_of_device", B_ANY_TYPE, (const void**)&class_of_device, &size);
	RemoteDevice* rd = new RemoteDevice(*bdaddr, class_of_device);

	// the name the server knows, if any
	BString name;
	if (message->FindString("name", &name) == B_OK && !name.IsEmpty()) {
		rd->fFriendlyName = name;
		rd->fFriendlyNameIsComplete = true;
	}

	// an LE device carries its address type; a classic one has none
	uint8 addressType;
	if (message->FindUInt8("address_type", &addressType) == B_OK)
		rd->fAddressType = addressType;

	rd->fDiscovererLocalDevice = localDevice != NULL
		? localDevice : LocalDevice::GetLocalDevice();

	return rd;
}


BString
RemoteDevice::GetFriendlyName(bool alwaysAsk)
{
	CALLED();
	if (!alwaysAsk) {
		if (!fFriendlyName.IsEmpty() && fFriendlyNameIsComplete)
			return fFriendlyName;
	}

	if (fDiscovererLocalDevice == NULL)
		fDiscovererLocalDevice = LocalDevice::GetLocalDevice();

	// without a name, the address is better than an error
	BString fallback = fFriendlyName.IsEmpty()
		? bdaddrUtils::ToString(fBdaddr) : fFriendlyName;

	if (fDiscovererLocalDevice == NULL || fMessenger == NULL)
		return fallback;

	void* remoteNameCommand = NULL;
	size_t size;

	// Issue inquiry command
	BMessage request(BT_MSG_HANDLE_SIMPLE_REQUEST);
	BMessage reply;

	request.AddInt32("hci_id", fDiscovererLocalDevice->ID());

	// Fill the request
	remoteNameCommand = buildRemoteNameRequest(fBdaddr, fPageRepetitionMode,
		fClockOffset, &size);

	request.AddData("raw command", B_ANY_TYPE, remoteNameCommand, size);

	request.AddInt16("eventExpected",  HCI_EVENT_CMD_STATUS);
	request.AddInt16("opcodeExpected",
		PACK_OPCODE(OGF_LINK_CONTROL, OCF_REMOTE_NAME_REQUEST));

	request.AddInt16("eventExpected",  HCI_EVENT_REMOTE_NAME_REQUEST_COMPLETE);

	// The answer waits for the controller, which may not give it when the
	// link drops in the middle: the Bluetooth preferences, asking from their
	// window, hung for good. A name request takes seconds at most.
	if (fMessenger->SendMessage(&request, &reply, B_INFINITE_TIMEOUT,
			20000000) == B_OK) {
		BString name;
		uint8 status;

		if ((reply.FindUInt8("status", &status) == B_OK) && (status == BT_OK)) {

			if ((reply.FindString("friendlyname", &name) == B_OK )) {
				fFriendlyName = name;
				fFriendlyNameIsComplete = true;
				return name;
			} else {
				return BString(""); // should not happen
			}

		} else {
			// seems we got a negative event
			return fallback;
		}
	}

	return fallback;
}


BString
RemoteDevice::GetFriendlyName()
{
	CALLED();
	return GetFriendlyName(false);
}


BString
RemoteDevice::GetCachedFriendlyName()
{
	CALLED();
	return fFriendlyName;
}


bdaddr_t
RemoteDevice::GetBluetoothAddress()
{
	CALLED();
	return fBdaddr;
}


uint16
RemoteDevice::GetClockOffset()
{
	// without the bit that tells whether it is known
	return fClockOffset & 0x7fff;
}


uint8
RemoteDevice::GetPageRepetitionMode()
{
	return fPageRepetitionMode;
}


bool
RemoteDevice::Equals(RemoteDevice* obj)
{
	CALLED();
	return bdaddrUtils::Compare(fBdaddr, obj->GetBluetoothAddress());
}


status_t
RemoteDevice::Connect()
{
	CALLED();
	// devices loaded from the paired list have no owner yet
	if (fDiscovererLocalDevice == NULL)
		fDiscovererLocalDevice = LocalDevice::GetLocalDevice();
	if (fDiscovererLocalDevice == NULL || fMessenger == NULL)
		return B_ERROR;

	BMessage request(BT_REQ_CREATE_CONN);

	request.AddInt32("hci_id", fDiscovererLocalDevice->ID());

	bdaddr_t bdaddr = GetBluetoothAddress();
	request.AddData("bdaddr", B_ANY_TYPE, &bdaddr, sizeof(bdaddr_t));

	request.AddString("name", GetFriendlyName());
	request.AddUInt32("record", fDeviceClass.Record());

	uint32 packetType = 0;
	fDiscovererLocalDevice->GetProperty("packet_type", &packetType);
	request.AddUInt16("packet type", (uint16)packetType);

	request.AddUInt8("pscan_rep_mode", fPageRepetitionMode);
	request.AddUInt8("pscan_mode", fScanMode);
	request.AddUInt16("clock_offset", fClockOffset);

	// An "address_type" (0 public, 1 random) asks the server for a Low
	// Energy connection. A classic device was seen without one, and its
	// request must not carry the field at all.
	if (fAddressType != kNoAddressType)
		request.AddUInt8("address_type", fAddressType);

	uint32 roleSwitch = 0;
	fDiscovererLocalDevice->GetProperty("role_switch_capable", &roleSwitch);
	request.AddUInt8("role_switch", roleSwitch != 0 ? 1 : 0);

	if (fMessenger->SendMessage(&request) == B_OK)
		return B_OK;
	return B_ERROR;
}


status_t
RemoteDevice::CancelConnection()
{
	CALLED();
	// devices loaded from the paired list have no owner yet
	if (fDiscovererLocalDevice == NULL)
		fDiscovererLocalDevice = LocalDevice::GetLocalDevice();
	if (fDiscovererLocalDevice == NULL || fMessenger == NULL)
		return B_ERROR;

	BMessage request(BT_REQ_CANCEL_CONN);

	request.AddInt32("hci_id", fDiscovererLocalDevice->ID());

	bdaddr_t bdaddr = GetBluetoothAddress();
	request.AddData("bdaddr", B_ANY_TYPE, &bdaddr, sizeof(bdaddr_t));

	if (fMessenger->SendMessage(&request) == B_OK)
		return B_OK;
	return B_ERROR;
}


status_t
RemoteDevice::Disconnect(bool removeDevice)
{
	CALLED();
	// devices loaded from the paired list have no owner yet
	if (fDiscovererLocalDevice == NULL)
		fDiscovererLocalDevice = LocalDevice::GetLocalDevice();
	if (fDiscovererLocalDevice == NULL || fMessenger == NULL)
		return B_ERROR;

	BMessage request(BT_REQ_DISCONNECT);
	if (removeDevice)
		request.what = BT_REQ_REMOVE_DEVICE;

	request.AddInt32("hci_id", fDiscovererLocalDevice->ID());

	bdaddr_t bdaddr = GetBluetoothAddress();
	request.AddData("bdaddr", B_ANY_TYPE, &bdaddr, sizeof(bdaddr_t));
	request.AddUInt8("reason", BT_REMOTE_USER_ENDED_CONNECTION);

	if (fMessenger->SendMessage(&request) == B_OK)
		return B_OK;
	return B_ERROR;
}


//  static RemoteDevice* GetRemoteDevice(Connection conn);
//  bool Authorize(Connection conn);
//  bool Encrypt(Connection conn, bool on);


RemoteDevice::ConnectionState
RemoteDevice::GetConnectionState()
{
	CALLED();
	BMessage request(BT_REQ_CONN_STATE);
	BMessage reply;

	// the server answers for the controller named: without it, there was
	// no state in the answer, and an uninitialized one, often 0 (CONNECTED),
	// was taken
	if (fDiscovererLocalDevice == NULL)
		return RemoteDevice::DISCONNECTED;
	request.AddInt32("hci_id", fDiscovererLocalDevice->ID());
	bdaddr_t bdaddr = GetBluetoothAddress();
	request.AddData("bdaddr", B_ANY_TYPE, &bdaddr, sizeof(bdaddr_t));

	if (fMessenger->SendMessage(&request, &reply) != B_OK)
		return RemoteDevice::DISCONNECTED;

	uint8 conn_state;
	if (reply.FindUInt8("conn state", &conn_state) != B_OK)
		return RemoteDevice::DISCONNECTED;
	return static_cast<RemoteDevice::ConnectionState>(conn_state);
}


//  bool IsAuthorized(Connection conn);


bool
RemoteDevice::IsEncrypted()
{
	CALLED();
	return true;
}


LocalDevice*
RemoteDevice::GetLocalDeviceOwner()
{
	CALLED();
	return fDiscovererLocalDevice;
}


/* Private */
void
RemoteDevice::SetLocalDeviceOwner(LocalDevice* ld)
{
	CALLED();
	fDiscovererLocalDevice = ld;
}


/* Constructor */
RemoteDevice::RemoteDevice(const bdaddr_t address, uint8 record[3])
	:
	BluetoothDevice(),
	fDiscovererLocalDevice(NULL),
	fPageRepetitionMode(1),
	fScanMode(0),
	fClockOffset(0),
	fAddressType(kNoAddressType)
{
	CALLED();
	fBdaddr = address;
	fDeviceClass.SetRecord(record);
	fMessenger = _RetrieveBluetoothMessenger();
}


RemoteDevice::RemoteDevice(const BString& address)
	:
	BluetoothDevice(),
	fDiscovererLocalDevice(NULL),
	fPageRepetitionMode(1),
	fScanMode(0),
	fClockOffset(0),
	fAddressType(kNoAddressType)
{
	CALLED();
	fBdaddr = bdaddrUtils::FromString((const char*)address.String());
	fMessenger = _RetrieveBluetoothMessenger();
}


RemoteDevice::~RemoteDevice()
{
	CALLED();
	delete fMessenger;
}


BString
RemoteDevice::GetProperty(const char* property) /* Throwing */
{
	return NULL;
}


status_t
RemoteDevice::GetProperty(const char* property, uint32* value) /* Throwing */
{
	CALLED();
	return B_ERROR;
}


DeviceClass
RemoteDevice::GetDeviceClass()
{
	CALLED();
	return fDeviceClass;
}

} /* end namespace Bluetooth */
