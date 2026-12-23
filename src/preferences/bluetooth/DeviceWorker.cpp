/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


#include "DeviceWorker.h"

#include <string.h>

#include <Alert.h>
#include <Catalog.h>
#include <MediaAddOn.h>
#include <MediaRoster.h>
#include <MessageQueue.h>
#include <ObjectList.h>
#include <ParameterWeb.h>

#include <bluetooth/LocalDevice.h>
#include <bluetooth/RemoteDevice.h>
#include <bluetooth/bdaddrUtils.h>
#include <bluetoothserver_p.h>

#include "defs.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Device window"


using namespace Bluetooth;


static BContinuousParameter*
SpeakerVolumeParameter(BParameterWeb* web)
{
	for (int32 i = 0; web != NULL && i < web->CountParameters(); i++) {
		BContinuousParameter* parameter
			= dynamic_cast<BContinuousParameter*>(web->ParameterAt(i));
		if (parameter != NULL && strcmp(parameter->Kind(), B_GAIN) == 0)
			return parameter;
	}
	return NULL;
}


DeviceWorker::DeviceWorker(const char* address, const BMessenger& window)
	:
	BLooper("bluetooth device worker"),
	fAddress(address),
	fWindow(window)
{
}


void
DeviceWorker::MessageReceived(BMessage* message)
{
	const char* name = message->GetString("name", "");

	switch (message->what) {
		case kMsgWorkConnect:
			_Connect(message->GetBool("connect", true));
			break;

		case kMsgWorkForget:
			_Forget();
			break;

		case kMsgWorkAudioInfo:
			_SendAudioInfo(name);
			break;

		case kMsgWorkAudioOutput:
			_UseAsAudioOutput(name);
			break;

		case kMsgWorkVolume:
			// only the last one counts while the slider is moved
			if (MessageQueue()->FindMessage(kMsgWorkVolume, 0) == NULL)
				_SetVolume(name, message->GetFloat("percent", 0));
			break;

		default:
			BLooper::MessageReceived(message);
			break;
	}
}


void
DeviceWorker::_Connect(bool connect)
{
	LocalDevice* local = ActiveLocalDevice != NULL
		? ActiveLocalDevice : LocalDevice::GetLocalDevice();
	if (local == NULL)
		return;

	bdaddr_t address = bdaddrUtils::FromString(fAddress.String());
	BObjectList<RemoteDevice> devices = RemoteDevice::GetRemoteDevices(local);
	for (int32 i = 0; i < devices.CountItems(); i++) {
		RemoteDevice* device = devices.ItemAt(i);
		if (bdaddrUtils::Compare(device->GetBluetoothAddress(), address)) {
			if (connect)
				device->Connect();
			else
				device->Disconnect(false);
		}
		// the list does not own them
		delete device;
	}
}


/*!	Has the server forget the device, and asks it afterwards whether it did:
	it handles the requests in their order.
*/
void
DeviceWorker::_Forget()
{
	status_t status = B_DEV_NOT_READY;
	LocalDevice* local = ActiveLocalDevice != NULL
		? ActiveLocalDevice : LocalDevice::GetLocalDevice();
	if (local != NULL) {
		status = B_NAME_NOT_FOUND;
		bdaddr_t address = bdaddrUtils::FromString(fAddress.String());
		BObjectList<RemoteDevice> devices
			= RemoteDevice::GetRemoteDevices(local);
		for (int32 i = 0; i < devices.CountItems(); i++) {
			RemoteDevice* device = devices.ItemAt(i);
			if (bdaddrUtils::Compare(device->GetBluetoothAddress(), address))
				status = device->Disconnect(true);
			delete device;
		}
	}

	if (status == B_OK || status == B_NAME_NOT_FOUND) {
		BMessage request(BT_MSG_GET_DEVICE_INFO);
		BMessage reply;
		request.AddString("address", fAddress);
		status = BMessenger(BLUETOOTH_SIGNATURE).SendMessage(&request, &reply,
			5000000, 5000000);
		if (status == B_OK && reply.what != BT_MSG_GET_DEVICE_INFO)
			status = B_TIMED_OUT;
		else if (status == B_OK && reply.HasString("name"))
			status = B_ERROR;
	}

	BMessage done(kMsgForgetDone);
	done.AddInt32("status", status);
	fWindow.SendMessage(&done);
}


/*!	The live audio output of the device: the Bluetooth audio media add-on
	names it after the device. The node has to be released.
*/
bool
DeviceWorker::_FindOutput(const char* name, media_node* node)
{
	BString outputName;
	outputName.SetToFormat("%s (Bluetooth)", name);
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return false;

	live_node_info live[32];
	int32 count = 32;
	media_format format;
	format.type = B_MEDIA_RAW_AUDIO;
	if (roster->GetLiveNodes(live, &count, &format, NULL, NULL,
			B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT) != B_OK)
		return false;
	for (int32 i = 0; i < count; i++) {
		if (outputName == live[i].name)
			return roster->GetNodeFor(live[i].node.node, node) == B_OK;
	}
	return false;
}


void
DeviceWorker::_SendAudioInfo(const char* name)
{
	BMessage info(kMsgAudioInfo);
	media_node node;
	bool found = _FindOutput(name, &node);
	info.AddBool("found", found);
	if (found) {
		BMediaRoster* roster = BMediaRoster::Roster();
		media_node current;
		bool isCurrent = false;
		if (roster->GetAudioOutput(&current) == B_OK) {
			isCurrent = current.node == node.node;
			roster->ReleaseNode(current);
		}
		info.AddBool("current", isCurrent);

		BParameterWeb* web = NULL;
		if (roster->GetParameterWebFor(node, &web) == B_OK) {
			BContinuousParameter* parameter = SpeakerVolumeParameter(web);
			float value;
			size_t size = sizeof(value);
			bigtime_t when;
			if (parameter != NULL
				&& parameter->GetValue(&value, &size, &when) == B_OK) {
				info.AddFloat("percent", value);
			}
		}
		delete web;
		roster->ReleaseNode(node);
	}
	fWindow.SendMessage(&info);
}


void
DeviceWorker::_UseAsAudioOutput(const char* name)
{
	BString outputName;
	outputName.SetToFormat("%s (Bluetooth)", name);
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return;

	dormant_node_info outputs[32];
	int32 count = 32;
	media_format format;
	format.type = B_MEDIA_RAW_AUDIO;
	format.u.raw_audio = media_raw_audio_format::wildcard;
	if (roster->GetDormantNodes(outputs, &count, &format, NULL, NULL,
			B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT) != B_OK)
		return;
	for (int32 i = 0; i < count; i++) {
		if (outputName != outputs[i].name)
			continue;
		status_t status = roster->SetAudioOutput(outputs[i]);
		if (status != B_OK) {
			BString text;
			text.SetToFormat(B_TRANSLATE("%s could not be made the audio "
				"output: %s"), name, strerror(status));
			(new BAlert(B_TRANSLATE("Bluetooth"), text.String(),
				B_TRANSLATE("OK")))->Go(NULL);
		}
		break;
	}
	_SendAudioInfo(name);
}


void
DeviceWorker::_SetVolume(const char* name, float percent)
{
	media_node node;
	if (!_FindOutput(name, &node))
		return;
	BParameterWeb* web = NULL;
	if (BMediaRoster::Roster()->GetParameterWebFor(node, &web) == B_OK) {
		BContinuousParameter* parameter = SpeakerVolumeParameter(web);
		if (parameter != NULL)
			parameter->SetValue(&percent, sizeof(percent), system_time());
	}
	delete web;
	BMediaRoster::Roster()->ReleaseNode(node);
}
