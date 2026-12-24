/*
 * Copyright 2008-2009, Oliver Ruiz Dorantes, <oliver.ruiz.dorantes@gmail.com>
 * Copyright 2021, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 * 		Fredrik Modéen <fredrik_at_modeen.se>
 */

#include <stdio.h>

#include <Alert.h>
#include <Catalog.h>
#include <Messenger.h>

#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <Path.h>

#include <LayoutBuilder.h>
#include <SpaceLayoutItem.h>

#include <PincodeWindow.h>
#include <bluetooth/RemoteDevice.h>
#include <bluetooth/bdaddrUtils.h>
#include <bluetoothserver_p.h>

#include "BluetoothWindow.h"
#include "defs.h"
#include "InquiryPanel.h"
#include "RemoteDevicesView.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Remote devices"

static const uint32 kMsgAddDevices = 'ddDv';
static const uint32 kMsgRemoveDevice = 'rmDv';
static const uint32 kMsgPairDevice = 'trDv';
static const uint32 kMsgDisconnectDevice = 'dsDv';
static const uint32 kMsgConnComplete = 'cmDv';
static const uint32 kMsgCancelConn = 'cnDv';
static const uint32 kMsgConnectToggle = 'ctDv';
static const uint32 kMsgDeviceDetails = 'dtDv';
//static const uint32 kMsgBlockDevice = 'blDv';

// the "change" of BT_NOTICE_BONDS_CHANGED
static const int32 kBondMade = 0;
static const int32 kBondRemoved = 2;
static const int32 kBondsRead = 3;
//static const uint32 kMsgRefreshDevices = 'rfDv';


class DeviceListView : public BListView
{
public:
	DeviceListView(const char* name, list_view_type type)
		:
		BListView(name, type)
	{
	}


	void
	SelectionChanged()
	{
		RemoteDevicesView* remoteDevicesView = static_cast<RemoteDevicesView*>(Parent()->Parent());
		remoteDevicesView->DeviceSelected();
	}
};


RemoteDevicesView::RemoteDevicesView(const char* name, uint32 flags)
 :	BView(name, flags)
{
	// the catalog misses the keys with an ellipsis: add it afterwards
	BString addLabel(B_TRANSLATE("Add device"));
	addLabel << B_UTF8_ELLIPSIS;
	addButton = new BButton("add", addLabel.String(),
		new BMessage(kMsgAddDevices));

	removeButton = new BButton("remove", B_TRANSLATE("Remove"),
		new BMessage(kMsgRemoveDevice));
	removeButton->SetEnabled(false);

	fConnectButton = new BButton("connect", B_TRANSLATE("Disconnect"),
		new BMessage(kMsgConnectToggle));
	fConnectButton->SetEnabled(false);

	/*
		blockButton = new BButton("block", B_TRANSLATE("As blocked"),
			new BMessage(kMsgBlockDevice));

		//TODO:Here use GetFriendlyName(true)
		availButton = new BButton("check", B_TRANSLATE("Refresh" B_UTF8_ELLIPSIS),
			new BMessage(kMsgRefreshDevices));
	*/
	// Set up device list
	fDeviceList = new DeviceListView("DeviceList", B_SINGLE_SELECTION_LIST);

	fScrollView = new BScrollView("ScrollView", fDeviceList, 0, false, true);

	BLayoutBuilder::Group<>(this, B_HORIZONTAL, B_USE_DEFAULT_SPACING)
		.SetInsets(B_USE_WINDOW_SPACING)
		.Add(fScrollView)
		.AddGroup(B_VERTICAL)
			.Add(addButton)
			.Add(fConnectButton)
			.Add(removeButton)
			.AddGlue()
		.End()
	.End();
}


RemoteDevicesView::~RemoteDevicesView(void)
{
}


void
RemoteDevicesView::AttachedToWindow(void)
{
	fDeviceList->SetTarget(this);
	fDeviceList->SetInvocationMessage(new BMessage(kMsgDeviceDetails));
	addButton->SetTarget(this);
	removeButton->SetTarget(this);
	fConnectButton->SetTarget(this);
//	blockButton->SetTarget(this);
//	availButton->SetTarget(this);

	LoadRemoteDevices();
	LoadSettings();
	fDeviceList->Select(0);
	fConnectingDeviceItem = NULL;
}


void
RemoteDevicesView::AddRemoteDevice(BMessage* device)
{
	RemoteDevice* rd = RemoteDevice::ParseRemoteDevice(ActiveLocalDevice, device);

	DeviceListItem* deviceItem = new DeviceListItem(rd);
	deviceItem->SetOwnsDevice(true);
	deviceItem->SetConnectionState(rd->GetConnectionState());

	BMessage message(kMsgAddToRemoteList);
	message.AddPointer("device", deviceItem);
	MessageReceived(&message);
}


void
RemoteDevicesView::LoadRemoteDevices()
{
	BObjectList<RemoteDevice> rdList = RemoteDevice::GetRemoteDevices(ActiveLocalDevice);

	if (rdList.IsEmpty())
		return;

	BMessage device;
	for (int32 i = 0; i < rdList.CountItems(); i++) {
		RemoteDevice* remote = rdList.ItemAt(i);

		DeviceListItem* deviceItem = new DeviceListItem(remote);
		deviceItem->SetOwnsDevice(true);
		deviceItem->SetConnectionState(remote->GetConnectionState());

		BMessage message(kMsgAddToRemoteList);
		message.AddPointer("device", deviceItem);
		MessageReceived(&message);
	}
}


void
RemoteDevicesView::PairDevice(DeviceListItem* device)
{
	if (device == NULL)
		return;

	RemoteDevice* remote = dynamic_cast<RemoteDevice*>(device->Device());
	if (remote == NULL)
		return;

	fConnectingDeviceItem = device;
	fConnectingDeviceItem->SetConnectionState(RemoteDevice::CONNECTING);
	DeviceSelected();

	remote->Connect();
}


void
RemoteDevicesView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgAddDevices:
		{
			InquiryPanel* inquiryPanel= new InquiryPanel(
				BRect(100, 100, 450, 450), ActiveLocalDevice);
			inquiryPanel->Show();
			break;
		}

		case kMsgDeviceDetails:
		{
			// a double click opens the window of the device
			DeviceListItem* device = static_cast<DeviceListItem*>(fDeviceList
				->ItemAt(fDeviceList->CurrentSelection(0)));
			if (device == NULL || device->Device() == NULL)
				break;
			BMessage show(BT_MSG_SHOW_DEVICE);
			show.AddString("address", bdaddrUtils::ToString(
				device->Device()->GetBluetoothAddress()));
			be_app->PostMessage(&show);
			break;
		}

		case kMsgRemoveDevice:
		{
			RemoteDevice* remote = NULL;
			DeviceListItem* device = static_cast<DeviceListItem*>(fDeviceList
				->ItemAt(fDeviceList->CurrentSelection(0)));

			if (device != NULL)
				remote = dynamic_cast<RemoteDevice*>(device->Device());

			fDeviceList->RemoveItem(fDeviceList->CurrentSelection(0));
			if (device != NULL && device == fConnectingDeviceItem)
				fConnectingDeviceItem = NULL;

			if (remote != NULL)
				remote->Disconnect(true);

			delete device;
			break;
		}

		case kMsgAddToRemoteList:
		{
			DeviceListItem* device = NULL;
			message->FindPointer("device", (void**)&device);
			bool isDuplicate = false;

			// check the list for duplicates
			for (int32 i = 0; i < fDeviceList->CountItems(); i++) {
				DeviceListItem* existingDevice
					= static_cast<DeviceListItem*>(fDeviceList->ItemAt(i));

				if (DeviceListItem::Compare(&existingDevice, &device)) {
					isDuplicate = true;
					break;
				}
			}

			DeviceListItem* listed = device;
			for (int32 i = 0; isDuplicate && i < fDeviceList->CountItems(); i++) {
				DeviceListItem* existingDevice
					= static_cast<DeviceListItem*>(fDeviceList->ItemAt(i));
				if (DeviceListItem::Compare(&existingDevice, &device))
					listed = existingDevice;
			}

			if (!isDuplicate) {
				// the search may have learnt the name after making the row
				device->UpdateName();
				fDeviceList->AddItem((BListItem*)device);
				fDeviceList->Invalidate();
				device->RequestKind(this);
			} else {
				delete device;
			}

			// the inquiry panel asks to pair the device it adds
			if (message->GetBool("pair", false)) {
				fDeviceList->Select(fDeviceList->IndexOf(listed));
				PairDevice(listed);
			}

			break;
		}

		case kMsgPairDevice:
		{
			PairDevice(static_cast<DeviceListItem*>(fDeviceList
				->ItemAt(fDeviceList->CurrentSelection(0))));
			break;
		}

		case BT_MSG_CONN_COMPLETED:
		{
			uint8 status;
			bdaddr_t* bdaddr;
			ssize_t size;

			message->FindUInt8("status", &status);

			// Remote Connection
			if (fConnectingDeviceItem == NULL &&
				message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &size) == B_OK) {

				for (int32 i = 0; i < fDeviceList->CountItems(); i++) {
					DeviceListItem* item = static_cast<DeviceListItem*>(fDeviceList->ItemAt(i));

					if (bdaddrUtils::Compare(item->Device()->GetBluetoothAddress(), *bdaddr))
						fConnectingDeviceItem = item;
				}
			}

			if (fConnectingDeviceItem == NULL)
				break;

			if (status == BT_OK) {
				fConnectingDeviceItem->SetConnectionState(RemoteDevice::CONNECTED);

				// A device paired right after the inquiry may show no name
				// yet: the search may have learnt it since (the row was made
				// before), else it is asked, quick with the connection up.
				// The row was looked at before: the device's own may have
				// a name the row never took, and showed "Audio" until the
				// preferences started again.
				RemoteDevice* remote = fConnectingDeviceItem->Device();
				if (!fConnectingDeviceItem->UpdateName()
					&& !fConnectingDeviceItem->HasName() && remote != NULL) {
					fConnectingDeviceItem->SetDevice(remote);
				}
				fConnectingDeviceItem->RequestKind(this);
				fDeviceList->InvalidateItem(
					fDeviceList->IndexOf(fConnectingDeviceItem));
			} else
				fConnectingDeviceItem->SetConnectionState(RemoteDevice::DISCONNECTED);

			DeviceSelected();

			fConnectingDeviceItem = NULL;
			break;
		}

		case kMsgDisconnectDevice:
		{
			DeviceListItem* device = static_cast<DeviceListItem*>(fDeviceList
				->ItemAt(fDeviceList->CurrentSelection(0)));
			if (device == NULL)
				break;

			RemoteDevice* remote = dynamic_cast<RemoteDevice*>(device->Device());
			if (remote == NULL)
				break;
			fConnectingDeviceItem = device;
			remote->Disconnect(false);

			break;
		}

		case BT_MSG_CONN_FAILED:
		case BT_MSG_DISCONN_COMPLETED:
		{
			bdaddr_t* bdaddr;
			ssize_t size;

			// Remote Disconnection
			if (fConnectingDeviceItem == NULL &&
				message->FindData("bdaddr", B_ANY_TYPE, (const void**)&bdaddr, &size) == B_OK) {

				for (int32 i = 0; i < fDeviceList->CountItems(); i++) {
					DeviceListItem* item = static_cast<DeviceListItem*>(fDeviceList->ItemAt(i));

					if (bdaddrUtils::Compare(item->Device()->GetBluetoothAddress(), *bdaddr))
						fConnectingDeviceItem = item;
				}
			}

			if (fConnectingDeviceItem == NULL)
				break;

			fConnectingDeviceItem->SetConnectionState(RemoteDevice::DISCONNECTED);
			fConnectingDeviceItem = NULL;

			DeviceSelected();
			break;
		}

		case kMsgCancelConn:
		{
			if (fConnectingDeviceItem != NULL)
				fConnectingDeviceItem->Device()->CancelConnection();
			break;
		}

		case BT_MSG_GET_DEVICE_INFO:
		{
			// the services of a device, asked for by DeviceListItem
			const char* address;
			if (message->FindString("address", &address) != B_OK)
				break;
			DeviceListItem* device
				= _FindItem(bdaddrUtils::FromString(address));
			if (device != NULL && device->SetServices(*message))
				fDeviceList->InvalidateItem(fDeviceList->IndexOf(device));
			break;
		}

		case kMsgDeviceForgotten:
		{
			const char* address;
			if (message->FindString("address", &address) == B_OK)
				_RemoveDevice(bdaddrUtils::FromString(address));
			break;
		}

		case B_OBSERVER_NOTICE_CHANGE:
		{
			if (message->GetInt32(B_OBSERVE_WHAT_CHANGE, 0)
					!= BT_NOTICE_BONDS_CHANGED) {
				break;
			}

			int32 change = message->GetInt32("change", -1);
			const void* address;
			ssize_t size;
			if (change == kBondRemoved
				&& message->FindData("address", B_RAW_TYPE, &address, &size)
					== B_OK && size == sizeof(bdaddr_t)) {
				_RemoveDevice(*(const bdaddr_t*)address);
			} else if (change == kBondMade || change == kBondsRead) {
				// a device that paired with us, or the bonds of a
				// controller that just started
				LoadRemoteDevices();
			}
			break;
		}

		case kMsgConnectToggle:
		{
			DeviceListItem* device = static_cast<DeviceListItem*>(fDeviceList
				->ItemAt(fDeviceList->CurrentSelection(0)));
			if (device == NULL)
				break;

			BMessage action;
			switch (device->GetConnectionState()) {
				case RemoteDevice::CONNECTED:
					action.what = kMsgDisconnectDevice;
					break;
				case RemoteDevice::CONNECTING:
					action.what = kMsgCancelConn;
					break;
				default:
					action.what = kMsgPairDevice;
					break;
			}
			MessageReceived(&action);
			break;
		}

		default:
			BView::MessageReceived(message);
			break;
	}
}


void
RemoteDevicesView::DeviceSelected()
{
	DeviceListItem* device = static_cast<DeviceListItem*>(fDeviceList
				->ItemAt(fDeviceList->CurrentSelection(0)));

	removeButton->SetEnabled(device != NULL);
	fConnectButton->SetEnabled(device != NULL);
	if (device == NULL)
		return;

	switch (device->GetConnectionState()) {
		case RemoteDevice::CONNECTING:
			fConnectButton->SetLabel(B_TRANSLATE("Cancel"));
			break;
		case RemoteDevice::CONNECTED:
			fConnectButton->SetLabel(B_TRANSLATE("Disconnect"));
			break;
		case RemoteDevice::DISCONNECTED:
			fConnectButton->SetLabel(B_TRANSLATE("Connect"));
			break;
	}

	// the states are shown in the list too
	fDeviceList->Invalidate();
}


DeviceListItem*
RemoteDevicesView::_FindItem(const bdaddr_t& address)
{
	for (int32 i = 0; i < fDeviceList->CountItems(); i++) {
		DeviceListItem* item
			= static_cast<DeviceListItem*>(fDeviceList->ItemAt(i));
		if (bdaddrUtils::Compare(item->Device()->GetBluetoothAddress(),
				address)) {
			return item;
		}
	}
	return NULL;
}


void
RemoteDevicesView::_RemoveDevice(const bdaddr_t& address)
{
	DeviceListItem* item = _FindItem(address);
	if (item == NULL)
		return;

	if (item == fConnectingDeviceItem)
		fConnectingDeviceItem = NULL;
	fDeviceList->RemoveItem(item);
	delete item;
	DeviceSelected();
}


void
RemoteDevicesView::LoadSettings(void)
{

}


bool
RemoteDevicesView::IsDefaultable(void)
{
	return true;
}

