/*
 * Copyright 2026, Andrea Bernardi
 * SPDX-License-Identifier: MIT
 */


#include "DeviceWindow.h"

#include <stdio.h>
#include <string.h>

#include <algorithm>

#include <Alert.h>
#include <Application.h>
#include <Box.h>
#include <Button.h>
#include <Catalog.h>
#include <ControlLook.h>
#include <LayoutBuilder.h>
#include <MediaAddOn.h>
#include <MediaRoster.h>
#include <MessageRunner.h>
#include <Messenger.h>
#include <ObjectList.h>
#include <ParameterWeb.h>
#include <Roster.h>
#include <Slider.h>
#include <StringList.h>
#include <StringView.h>
#include <TextView.h>

#include <bluetooth/LocalDevice.h>
#include <bluetooth/RemoteDevice.h>
#include <bluetooth/bdaddrUtils.h>
#include <bluetoothserver_p.h>

#include "DeviceIcon.h"
#include "defs.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Device window"


using namespace Bluetooth;

static const uint32 kMsgUpdate = 'dwUp';
static const uint32 kMsgAudioOutput = 'dwAo';
static const uint32 kMsgVolume = 'dwVo';
static const uint32 kMsgConnect = 'dwCo';
static const uint32 kMsgForget = 'dwFo';
static const uint32 kMsgInputSettings = 'dwIn';

static const char* kInputSignature = "application/x-vnd.Haiku-Input";
// the message the Input preferences take to show one device
static const uint32 kMsgSelectInputDevice = 'slDv';

static const uint16 kAudioSink = 0x110b;
static const uint16 kHumanInterfaceDevice = 0x1124;


class DeviceIconView : public BView {
public:
	DeviceIconView()
		:
		BView("icon", B_WILL_DRAW),
		fKind(DEVICE_KIND_OTHER)
	{
		float size = be_control_look->DefaultLabelSpacing() * 8;
		SetExplicitSize(BSize(size, size));
		SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	}

	void SetKind(device_kind kind)
	{
		if (kind == fKind)
			return;
		fKind = kind;
		Invalidate();
	}

	virtual void Draw(BRect updateRect)
	{
		DrawDeviceIcon(this, Bounds(), fKind);
	}

private:
	device_kind	fKind;
};


/*!	What a service class (Bluetooth Assigned Numbers) means to the user. The
	roles of a profile go under one name, and what only the stack cares about
	(device identification, generic audio) under none.
*/
static const char*
ServiceName(uint16 serviceClass)
{
	switch (serviceClass) {
		case 0x1101: return B_TRANSLATE("Serial port");
		case 0x1103: return B_TRANSLATE("Dial-up networking");
		case 0x1105:
		case 0x1106: return B_TRANSLATE("File transfer");
		case 0x1108:
		case 0x1112: return B_TRANSLATE("Headset");
		case 0x110a: return B_TRANSLATE("Audio source");
		case 0x110b: return B_TRANSLATE("Speakers or headphones");
		case 0x110c:
		case 0x110e:
		case 0x110f: return B_TRANSLATE("Remote control");
		case 0x1115:
		case 0x1116: return B_TRANSLATE("Network");
		case 0x111e:
		case 0x111f: return B_TRANSLATE("Hands-free");
		case 0x1124: return B_TRANSLATE("Input device");
		case 0x112d: return B_TRANSLATE("SIM access");
		case 0x112f: return B_TRANSLATE("Phone book");
		case 0x1132: return B_TRANSLATE("Messages");
		default: return NULL;
	}
}


/*!	What the pairing is worth, from the type of the link key. */
static const char*
PairingName(bool paired, uint8 keyType)
{
	if (!paired)
		return B_TRANSLATE("Not paired");
	switch (keyType) {
		case 0x00:
			return B_TRANSLATE("Paired (PIN code)");
		case 0x04:
		case 0x07:
			return B_TRANSLATE("Paired, without confirmation (Just Works)");
		case 0x05:
		case 0x08:
			return B_TRANSLATE("Paired, confirmed by number");
		default:
			return B_TRANSLATE("Paired");
	}
}


DeviceWindow::DeviceWindow(const char* address)
	:
	BWindow(BRect(0, 0, 400, 300), B_TRANSLATE("Bluetooth device"),
		B_TITLED_WINDOW, B_NOT_ZOOMABLE | B_NOT_RESIZABLE
			| B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS),
	fAddress(address),
	fConnected(false),
	fAudioSink(false),
	fVolumeTouched(0),
	fPoller(NULL),
	fRequestSent(0),
	fInfoKnown(false),
	fUseAsOutput(false)
{
	fIcon = new DeviceIconView();
	fNameView = new BStringView("name", "");
	BFont font(be_bold_font);
	font.SetSize(font.Size() * 1.4f);
	fNameView->SetFont(&font);
	fStatusView = new BStringView("status", "");

	fTypeView = new BStringView("type", "");
	fAddressView = new BStringView("address", address);
	fPairingView = new BStringView("pairing", "");
	fBatteryLabel = new BStringView("battery label", B_TRANSLATE("Battery:"));
	fBatteryView = new BStringView("battery", "");

	fServicesView = new BTextView("services");
	fServicesView->MakeEditable(false);
	fServicesView->MakeSelectable(false);
	fServicesView->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	fInputButton = new BButton("input settings",
		B_TRANSLATE("Input settings" B_UTF8_ELLIPSIS),
		new BMessage(kMsgInputSettings));
	fInputButton->Hide();

	fAudioStatus = new BStringView("audio status", "");
	fAudioOutputButton = new BButton("audio output",
		B_TRANSLATE("Use as audio output"), new BMessage(kMsgAudioOutput));
	fVolumeSlider = new BSlider("volume", B_TRANSLATE("Speaker volume"),
		new BMessage(kMsgVolume), 0, 100, B_HORIZONTAL);
	fVolumeSlider->SetModificationMessage(new BMessage(kMsgVolume));
	fVolumeSlider->SetHashMarks(B_HASH_MARKS_NONE);

	fConnectButton = new BButton("connect", B_TRANSLATE("Connect"),
		new BMessage(kMsgConnect));
	fForgetButton = new BButton("forget", B_TRANSLATE("Forget" B_UTF8_ELLIPSIS),
		new BMessage(kMsgForget));

	BBox* deviceBox = new BBox("device");
	deviceBox->SetLabel(B_TRANSLATE("Device"));
	BBox* servicesBox = new BBox("services");
	servicesBox->SetLabel(B_TRANSLATE("Services"));
	fAudioBox = new BBox("audio");
	fAudioBox->SetLabel(B_TRANSLATE("Audio"));

	const float spacing = be_control_look->DefaultItemSpacing();

	BLayoutBuilder::Grid<>(deviceBox, spacing, spacing / 2)
		.SetInsets(spacing, spacing * 2, spacing, spacing)
		.Add(new BStringView("type label", B_TRANSLATE("Type:")), 0, 0)
		.Add(fTypeView, 1, 0)
		.Add(new BStringView("address label", B_TRANSLATE("Address:")), 0, 1)
		.Add(fAddressView, 1, 1)
		.Add(new BStringView("pairing label", B_TRANSLATE("Pairing:")), 0, 2)
		.Add(fPairingView, 1, 2)
		.Add(fBatteryLabel, 0, 3)
		.Add(fBatteryView, 1, 3);

	BLayoutBuilder::Group<>(servicesBox, B_VERTICAL, spacing / 2)
		.SetInsets(spacing, spacing * 2, spacing, spacing)
		.Add(fServicesView)
		.AddGlue()
		.AddGroup(B_HORIZONTAL, 0)
			.AddGlue()
			.Add(fInputButton)
		.End();

	BLayoutBuilder::Group<>(fAudioBox, B_VERTICAL, spacing / 2)
		.SetInsets(spacing, spacing * 2, spacing, spacing)
		.AddGroup(B_HORIZONTAL, spacing)
			.Add(fAudioStatus)
			.AddGlue()
			.Add(fAudioOutputButton)
		.End()
		.Add(fVolumeSlider);

	BLayoutBuilder::Group<>(this, B_VERTICAL, spacing)
		.SetInsets(B_USE_WINDOW_SPACING)
		.AddGroup(B_HORIZONTAL, spacing)
			.Add(fIcon)
			.AddGroup(B_VERTICAL, 0)
				.AddGlue()
				.Add(fNameView)
				.Add(fStatusView)
				.AddGlue()
			.End()
			.AddGlue()
		.End()
		.AddGroup(B_HORIZONTAL, spacing)
			.Add(deviceBox)
			.Add(servicesBox)
		.End()
		.Add(fAudioBox)
		.AddGroup(B_HORIZONTAL, spacing)
			.Add(fForgetButton)
			.AddGlue()
			.Add(fConnectButton)
		.End();

	_Update();

	BMessage update(kMsgUpdate);
	fPoller = new BMessageRunner(BMessenger(this), &update, 2000000);
	CenterOnScreen();
}


DeviceWindow::~DeviceWindow()
{
	delete fPoller;
}


void
DeviceWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgUpdate:
			_Update();
			break;

		case BT_MSG_GET_DEVICE_INFO:
			fRequestSent = 0;
			_UpdateFrom(message);
			break;

		case kMsgAudioOutput:
			UseAsAudioOutput();
			break;

		case kMsgVolume:
			fVolumeTouched = system_time();
			_SetSpeakerVolume(fVolumeSlider->Value());
			break;

		case kMsgConnect:
			_Connect(!fConnected);
			break;

		case kMsgForget:
			_Forget();
			break;

		case kMsgInputSettings:
			_OpenInputSettings();
			break;

		default:
			BWindow::MessageReceived(message);
			break;
	}
}


/*!	Asks the server what it knows of the device, without waiting: the reply
	comes to MessageReceived(). One request at a time, unless the server
	did not answer the last one for long.
*/
void
DeviceWindow::_Update()
{
	if (fRequestSent != 0 && system_time() - fRequestSent < 5000000)
		return;

	BMessage request(BT_MSG_GET_DEVICE_INFO);
	request.AddString("address", fAddress);
	if (BMessenger(BLUETOOTH_SIGNATURE).SendMessage(&request, this, 1000000)
			!= B_OK) {
		_UpdateFrom(NULL);
		return;
	}
	fRequestSent = system_time();
}


void
DeviceWindow::_UpdateFrom(const BMessage* reply)
{
	if (reply == NULL || !reply->HasString("name")) {
		fStatusView->SetText(B_TRANSLATE("The Bluetooth server does not "
			"know this device"));
		fConnectButton->SetEnabled(false);
		fForgetButton->SetEnabled(false);
		return;
	}
	const BMessage& info = *reply;

	fName = info.GetString("name", "");
	BString title(fName.IsEmpty() ? fAddress : fName);
	SetTitle(title.String());
	fNameView->SetText(title.String());

	fConnected = info.GetInt8("connection state", -1)
		== RemoteDevice::CONNECTED;
	bool encrypted = info.GetBool("encrypted", false);
	BString status;
	if (fConnected) {
		status = encrypted ? B_TRANSLATE("Connected, encrypted")
			: B_TRANSLATE("Connected");
	} else
		status = B_TRANSLATE("Not connected");
	fStatusView->SetText(status.String());

	const uint8* deviceClass;
	ssize_t size;
	device_kind kind = DEVICE_KIND_OTHER;
	if (info.FindData("class_of_device", B_RAW_TYPE,
			(const void**)&deviceClass, &size) == B_OK && size == 3) {
		kind = DeviceKind(deviceClass[1] & 0x1f, (deviceClass[0] >> 2) & 0x3f);
	}

	// the services, as the device told them (SDP)
	fAudioSink = false;
	bool inputDevice = false;
	BString services;
	BStringList names;
	uint16 serviceClass;
	for (int32 i = 0; info.FindUInt16("service class", i, &serviceClass)
			== B_OK; i++) {
		fAudioSink = fAudioSink || serviceClass == kAudioSink;
		inputDevice = inputDevice || serviceClass == kHumanInterfaceDevice;
		const char* name = ServiceName(serviceClass);
		if (name == NULL || names.HasString(name))
			continue;
		names.Add(name);
	}
	if (names.IsEmpty())
		names.Add(B_TRANSLATE("Not known until connected"));
	services = names.Join("\n");
	if (services != fServicesView->Text()) {
		// one per line, and the view as tall as they are
		fServicesView->SetText(services.String());
		float width = 0;
		for (int32 i = 0; i < names.CountStrings(); i++)
			width = std::max(width, be_plain_font->StringWidth(names.StringAt(i)));
		font_height height;
		be_plain_font->GetHeight(&height);
		BSize size(width + 4, names.CountStrings()
			* ceilf(height.ascent + height.descent + height.leading) + 2);
		fServicesView->SetExplicitMinSize(size);
		fServicesView->SetExplicitPreferredSize(size);
	}

	// keyboards, mice and gamepads are set up in the Input preferences
	if (inputDevice && fInputButton->IsHidden())
		fInputButton->Show();
	else if (!inputDevice && !fInputButton->IsHidden())
		fInputButton->Hide();

	// a device of no class that is speakers still looks like speakers
	if (kind == DEVICE_KIND_OTHER && fAudioSink)
		kind = DEVICE_KIND_AUDIO;
	fIcon->SetKind(kind);
	fTypeView->SetText(DeviceKindName(kind));
	fPairingView->SetText(PairingName(info.GetBool("paired", false),
		info.GetUInt8("key type", 0xff)));

	int32 battery = info.GetInt32("battery", -1);
	if (battery >= 0) {
		BString text;
		text << battery << "%";
		fBatteryView->SetText(text.String());
		if (fBatteryView->IsHidden()) {
			fBatteryLabel->Show();
			fBatteryView->Show();
		}
	} else if (!fBatteryView->IsHidden()) {
		// most devices do not tell
		fBatteryLabel->Hide();
		fBatteryView->Hide();
	}

	fConnectButton->SetLabel(fConnected ? B_TRANSLATE("Disconnect")
		: B_TRANSLATE("Connect"));
	fConnectButton->SetEnabled(true);
	fForgetButton->SetEnabled(true);

	_UpdateAudio(fConnected);

	fInfoKnown = true;
	if (fUseAsOutput) {
		fUseAsOutput = false;
		UseAsAudioOutput();
	}
}


/*!	The audio part, for speakers and headphones only: whether they are the
	audio output of the system, and their volume.
*/
void
DeviceWindow::_UpdateAudio(bool connected)
{
	if (!fAudioSink) {
		if (!fAudioBox->IsHidden())
			fAudioBox->Hide();
		return;
	}
	if (fAudioBox->IsHidden())
		fAudioBox->Show();

	media_node node;
	BString outputName;
	if (!_FindOutput(&node, &outputName)) {
		fAudioStatus->SetText(B_TRANSLATE("Not an audio output yet: restart "
			"the media services"));
		fAudioOutputButton->SetEnabled(false);
		fVolumeSlider->SetEnabled(false);
		return;
	}

	BMediaRoster* roster = BMediaRoster::Roster();
	media_node current;
	bool isOutput = roster->GetAudioOutput(&current) == B_OK
		&& current.node == node.node;
	roster->ReleaseNode(current);

	fAudioStatus->SetText(isOutput ? B_TRANSLATE("The audio output of the "
		"system") : B_TRANSLATE("Not the audio output"));
	fAudioOutputButton->SetEnabled(!isOutput);

	float percent;
	bool known = _SpeakerVolume(&percent);
	fVolumeSlider->SetEnabled(known);
	// not while the slider is moved: the old value would come back
	if (known && system_time() - fVolumeTouched > 1500000)
		fVolumeSlider->SetValue((int32)(percent + 0.5f));
	roster->ReleaseNode(node);
}


/*!	The live audio output of the device: the Bluetooth audio media add-on
	names it after the device.
*/
bool
DeviceWindow::_FindOutput(media_node* node, BString* outputName)
{
	outputName->SetToFormat("%s (Bluetooth)", fName.String());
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
		if (*outputName == live[i].name)
			return roster->GetNodeFor(live[i].node.node, node) == B_OK;
	}
	return false;
}


void
DeviceWindow::UseAsAudioOutput()
{
	if (!fInfoKnown) {
		// the output is named after the device: wait for its name
		fUseAsOutput = true;
		return;
	}

	BString outputName;
	outputName.SetToFormat("%s (Bluetooth)", fName.String());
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
				"output: %s"), fName.String(), strerror(status));
			(new BAlert(B_TRANSLATE("Bluetooth"), text.String(),
				B_TRANSLATE("OK")))->Go(NULL);
		}
		break;
	}
	_Update();
}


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


bool
DeviceWindow::_SpeakerVolume(float* percent)
{
	media_node node;
	BString outputName;
	if (!_FindOutput(&node, &outputName))
		return false;
	BParameterWeb* web = NULL;
	bool found = false;
	if (BMediaRoster::Roster()->GetParameterWebFor(node, &web) == B_OK) {
		BContinuousParameter* parameter = SpeakerVolumeParameter(web);
		float value;
		size_t size = sizeof(value);
		bigtime_t when;
		if (parameter != NULL
			&& parameter->GetValue(&value, &size, &when) == B_OK) {
			*percent = value;
			found = true;
		}
	}
	delete web;
	BMediaRoster::Roster()->ReleaseNode(node);
	return found;
}


void
DeviceWindow::_SetSpeakerVolume(float percent)
{
	media_node node;
	BString outputName;
	if (!_FindOutput(&node, &outputName))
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


void
DeviceWindow::_Connect(bool connect)
{
	LocalDevice* local = LocalDevice::GetLocalDevice();
	if (local == NULL)
		return;
	bdaddr_t address = bdaddrUtils::FromString(fAddress.String());
	BObjectList<RemoteDevice> devices = RemoteDevice::GetRemoteDevices(local);
	for (int32 i = 0; i < devices.CountItems(); i++) {
		RemoteDevice* device = devices.ItemAt(i);
		if (!bdaddrUtils::Compare(device->GetBluetoothAddress(), address))
			continue;
		if (connect)
			device->Connect();
		else
			device->Disconnect(false);
		break;
	}
	fStatusView->SetText(connect ? B_TRANSLATE("Connecting" B_UTF8_ELLIPSIS)
		: B_TRANSLATE("Disconnecting" B_UTF8_ELLIPSIS));
}


void
DeviceWindow::_Forget()
{
	BString text;
	text.SetToFormat(B_TRANSLATE("Forget %s?\n\nTo use it again, it has to be "
		"paired anew, and devices that keep the old pairing "
		"have to forget this computer too."), fName.String());
	BAlert* alert = new BAlert(B_TRANSLATE("Forget the device"), text.String(),
		B_TRANSLATE("Cancel"), B_TRANSLATE("Forget"), NULL,
		B_WIDTH_AS_USUAL, B_WARNING_ALERT);
	alert->SetShortcut(0, B_ESCAPE);
	if (alert->Go() != 1)
		return;

	LocalDevice* local = LocalDevice::GetLocalDevice();
	if (local == NULL)
		return;
	bdaddr_t address = bdaddrUtils::FromString(fAddress.String());
	BObjectList<RemoteDevice> devices = RemoteDevice::GetRemoteDevices(local);
	for (int32 i = 0; i < devices.CountItems(); i++) {
		if (bdaddrUtils::Compare(devices.ItemAt(i)->GetBluetoothAddress(),
				address)) {
			devices.ItemAt(i)->Disconnect(true);
			break;
		}
	}

	// a device without a bond leaves the list only this way
	BMessage forgotten(kMsgDeviceForgotten);
	forgotten.AddString("address", fAddress);
	be_app->PostMessage(&forgotten);

	PostMessage(B_QUIT_REQUESTED);
}


/*!	Opens the Input preferences on this device, or brings them to the front
	showing it when they are already open.
*/
void
DeviceWindow::_OpenInputSettings()
{
	BMessage select(kMsgSelectInputDevice);
	select.AddString("name", fName);
	status_t status = be_roster->Launch(kInputSignature, &select);
	if (status != B_OK && status != B_ALREADY_RUNNING) {
		BString text(B_TRANSLATE("The Input preferences could not be opened: "
			"%error%"));
		text.ReplaceFirst("%error%", strerror(status));
		BAlert* alert = new BAlert(B_TRANSLATE("Bluetooth device"),
			text.String(), B_TRANSLATE("OK"));
		alert->SetFlags(alert->Flags() | B_CLOSE_ON_ESCAPE);
		alert->Go(NULL);
	}
}
