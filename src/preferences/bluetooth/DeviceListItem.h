/*
 * Copyright 2009, Oliver Ruiz Dorantes, <oliver.ruiz.dorantes_at_gmail.com>
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#ifndef DEVICELISTITEM_H_
#define DEVICELISTITEM_H_

#include <ListItem.h>
#include <String.h>
#include <bluetoothserver_p.h>

#include "bluetooth/RemoteDevice.h"

#include "DeviceIcon.h"

namespace Bluetooth {


class DeviceListItem : public BListItem
{
	public:
		DeviceListItem(RemoteDevice*	bDevice);

		~DeviceListItem();

		void 			DrawItem(BView*, BRect, bool = false);
		void 			Update(BView* owner, const BFont* font);
		static float	IconSize();

		static int 		Compare(const void* firstArg, const void* secondArg);
		void 			SetDevice(RemoteDevice* bDevice);
		RemoteDevice* 	Device() const;
		// the devices of a search belong to it, the others to their row
		void			SetOwnsDevice(bool owns) { fOwnsDevice = owns; }
		// whether the device told its name; UpdateName() takes the one it
		// told meanwhile (to a search, say), without asking it again
		bool			HasName() const { return !fName.IsEmpty(); }
		bool			UpdateName();

		// a device whose class says nothing may still be known by its
		// services: RequestKind() asks the server for them, the reply
		// (BT_MSG_GET_DEVICE_INFO) goes to replyTo and then to SetServices(),
		// which returns whether the kind changed
		void			RequestKind(BHandler* replyTo);
		bool			SetServices(const BMessage& info);

		void 			SetConnectionState(RemoteDevice::ConnectionState connectionState);
		void			SetShowAddress(bool showAddress)
							{ fShowAddress = showAddress; }
		RemoteDevice::ConnectionState 	GetConnectionState();

	private:
		void			_UpdateKind();

		RemoteDevice*	fDevice;
		bool			fOwnsDevice;
		bdaddr_t		fAddress;
		DeviceClass		fClass;
		device_kind		fKind;
		bool			fAudioSink;
		BString			fName;
		int32			fRSSI;

		RemoteDevice::ConnectionState		fConnectionState;
		bool			fShowAddress;
};

}


#endif
