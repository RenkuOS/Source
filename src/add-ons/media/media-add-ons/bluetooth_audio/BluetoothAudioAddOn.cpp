/*
 * Copyright 2026, Felipe De Bene.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include <File.h>
#include <FindDirectory.h>
#include <MediaAddOn.h>
#include <MediaDefs.h>
#include <Message.h>
#include <ObjectList.h>
#include <Path.h>
#include <String.h>
#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth.h>
#include <bluetooth/LinkKeyUtils.h>

#include <stdio.h>
#include <string.h>

#include "BluetoothAudioNode.h"


struct audio_device {
	bdaddr_t		address;
	BString			name;
	flavor_info		flavor;
	media_format	format;
};


/*!	One output for every paired audio device: speakers, headphones (major
	class of device audio/video). The bluetooth_server keeps the list.
*/
class BluetoothAudioAddOn : public BMediaAddOn {
public:
								BluetoothAudioAddOn(image_id image);
	virtual						~BluetoothAudioAddOn();

	virtual	status_t			InitCheck(const char** failureText);
	virtual	int32				CountFlavors();
	virtual	status_t			GetFlavorAt(int32 index,
									const flavor_info** info);
	virtual	BMediaNode*			InstantiateNodeFor(const flavor_info* info,
									BMessage* config, status_t* error);
	virtual	status_t			GetConfigurationFor(BMediaNode* node,
									BMessage* config);
	virtual	bool				WantsAutoStart();
	virtual	status_t			AutoStart(int index, BMediaNode** node,
									int32* internalID, bool* hasMore);

private:
			void				_LoadDevices();

			BObjectList<audio_device, true> fDevices;
};


BluetoothAudioAddOn::BluetoothAudioAddOn(image_id image)
	:
	BMediaAddOn(image),
	fDevices(4)
{
	_LoadDevices();
}


BluetoothAudioAddOn::~BluetoothAudioAddOn()
{
}


status_t
BluetoothAudioAddOn::InitCheck(const char** failureText)
{
	return B_OK;
}


int32
BluetoothAudioAddOn::CountFlavors()
{
	return fDevices.CountItems();
}


status_t
BluetoothAudioAddOn::GetFlavorAt(int32 index, const flavor_info** info)
{
	audio_device* device = fDevices.ItemAt(index);
	if (device == NULL)
		return B_BAD_INDEX;
	*info = &device->flavor;
	return B_OK;
}


BMediaNode*
BluetoothAudioAddOn::InstantiateNodeFor(const flavor_info* info,
	BMessage* config, status_t* error)
{
	audio_device* device = fDevices.ItemAt(info->internal_id);
	if (device == NULL) {
		*error = B_BAD_INDEX;
		return NULL;
	}
	*error = B_OK;
	return new BluetoothAudioNode(this, info->internal_id,
		device->flavor.name, device->address);
}


status_t
BluetoothAudioAddOn::GetConfigurationFor(BMediaNode* node, BMessage* config)
{
	return B_OK;
}


bool
BluetoothAudioAddOn::WantsAutoStart()
{
	return false;
}


status_t
BluetoothAudioAddOn::AutoStart(int index, BMediaNode** node,
	int32* internalID, bool* hasMore)
{
	return B_NOT_SUPPORTED;
}


void
BluetoothAudioAddOn::_LoadDevices()
{
	static const uint8 kMajorClassAudioVideo = 0x04;

	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK)
		return;
	path.Append("Bluetooth_paired_devices");
	BFile file(path.Path(), B_READ_ONLY);
	BMessage devices;
	if (file.InitCheck() != B_OK || devices.Unflatten(&file) != B_OK)
		return;

	BMessage remote;
	for (int32 i = 0; devices.FindMessage("remote", i, &remote) == B_OK; i++) {
		const void* data;
		ssize_t size;
		if (remote.FindData("class_of_device", B_RAW_TYPE, &data, &size) != B_OK
			|| size != 3
			|| (((const uint8*)data)[1] & 0x1f) != kMajorClassAudioVideo) {
			continue;
		}
		const void* address;
		if (remote.FindData("bdaddr", B_ANY_TYPE, &address, &size) != B_OK
			|| size != sizeof(bdaddr_t)) {
			continue;
		}

		// A device without a link key was never paired, and the server
		// does not connect those: no output for it.
		linkkey_t key;
		linkkey_t nullKey = LinkKeyUtils::NullKey();
		if (remote.FindData("link key", B_ANY_TYPE, &data, &size) != B_OK
			|| size != sizeof(linkkey_t)) {
			continue;
		}
		memcpy(&key, data, sizeof(linkkey_t));
		if (LinkKeyUtils::Compare(&key, &nullKey))
			continue;

		// older files can list a device more than once: one output each
		bool listed = false;
		for (int32 j = 0; j < fDevices.CountItems(); j++) {
			if (bdaddrUtils::Compare(fDevices.ItemAt(j)->address,
					*(const bdaddr_t*)address)) {
				listed = true;
				break;
			}
		}
		if (listed)
			continue;

		audio_device* device = new audio_device();
		memcpy(&device->address, address, sizeof(bdaddr_t));
		if (remote.FindString("name", &device->name) != B_OK
			|| device->name.IsEmpty()) {
			device->name = "Bluetooth audio";
		}
		device->name << " (Bluetooth)";

		BluetoothAudioNode::GetFormat(&device->format);
		flavor_info& flavor = device->flavor;
		flavor.name = (char*)device->name.String();
		flavor.info = (char*)"Plays on a Bluetooth speaker or headphones.";
		flavor.kinds = B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT | B_TIME_SOURCE;
		flavor.flavor_flags = 0;
		flavor.internal_id = fDevices.CountItems();
		flavor.possible_count = 1;
		flavor.in_format_count = 1;
		flavor.in_formats = &device->format;
		flavor.out_format_count = 0;
		flavor.out_formats = NULL;
		fDevices.AddItem(device);
	}
}


extern "C" _EXPORT BMediaAddOn*
make_media_addon(image_id image)
{
	return new BluetoothAudioAddOn(image);
}
