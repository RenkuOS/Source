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
#include <Invoker.h>
#include <LayoutBuilder.h>
#include <MessageRunner.h>
#include <Messenger.h>
#include <Roster.h>
#include <Slider.h>
#include <StringList.h>
#include <StringView.h>
#include <TextView.h>

#include <bluetooth/RemoteDevice.h>
#include <bluetoothserver_p.h>

#include "DeviceIcon.h"
#include "DeviceWorker.h"
#include "defs.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Device window"


using namespace Bluetooth;

static const uint32 kMsgUpdate = 'dwUp';
static const uint32 kMsgVolume = 'dwVo';
static const uint32 kMsgConnect = 'dwCo';
static const uint32 kMsgForget = 'dwFo';
static const uint32 kMsgForgetConfirmed = 'dwFc';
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
	fVolumeSent(false),
	fVolumeWaiting(false),
	fPoller(NULL),
	fRequestSent(0),
	fInfoKnown(false),
	fUseAsOutput(false),
	fAudioAsked(false)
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
		B_TRANSLATE("Use as audio output"),
		new BMessage(kMsgUseAsAudioOutput));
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

	DeviceWorker* worker = new DeviceWorker(address, BMessenger(this));
	worker->Run();
	fWorker = BMessenger(worker);
	DeviceWorker* audioWorker = new DeviceWorker(address, BMessenger(this));
	audioWorker->Run();
	fAudioWorker = BMessenger(audioWorker);

	_Update();

	BMessage update(kMsgUpdate);
	fPoller = new BMessageRunner(BMessenger(this), &update, 2000000);
	CenterOnScreen();
}


DeviceWindow::~DeviceWindow()
{
	delete fPoller;
	// not waited for: they may still wait for an answer
	fWorker.SendMessage(B_QUIT_REQUESTED);
	fAudioWorker.SendMessage(B_QUIT_REQUESTED);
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

		case kMsgShowDeviceWindow:
			Activate();
			break;

		case kMsgUseAsAudioOutput:
			_UseAsAudioOutput();
			break;

		case kMsgAudioInfo:
			fAudioAsked = false;
			_UpdateAudioFrom(message);
			break;

		case kMsgVolume:
			fVolumeTouched = system_time();
			_SetSpeakerVolume(fVolumeSlider->Value());
			break;

		case kMsgVolumeDone:
			fVolumeSent = false;
			if (fVolumeWaiting)
				_SetSpeakerVolume(fVolumeSlider->Value());
			break;

		case kMsgConnect:
			_Connect(!fConnected);
			break;

		case kMsgForget:
			_Forget();
			break;

		case kMsgForgetConfirmed:
			if (message->GetInt32("which", 0) == 1) {
				fForgetButton->SetEnabled(false);
				fWorker.SendMessage(kMsgWorkForget);
			}
			break;

		case kMsgForgetDone:
			fForgetButton->SetEnabled(true);
			_ForgetDone(message->GetInt32("status", B_ERROR));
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

	_UpdateAudio();

	fInfoKnown = true;
	if (fUseAsOutput) {
		fUseAsOutput = false;
		_UseAsAudioOutput();
	}
}


/*!	The audio part, for speakers and headphones only: whether they are the
	audio output of the system, and their volume.
*/
void
DeviceWindow::_UpdateAudio()
{
	if (!fAudioSink) {
		if (!fAudioBox->IsHidden())
			fAudioBox->Hide();
		return;
	}
	if (fAudioBox->IsHidden())
		fAudioBox->Show();

	// one question at a time: a media node may take long to answer
	if (!fAudioAsked) {
		fAudioAsked = true;
		_AskAudioWorker(kMsgWorkAudioInfo);
	}
}


void
DeviceWindow::_UpdateAudioFrom(const BMessage* info)
{
	if (!info->GetBool("found", false)) {
		fAudioStatus->SetText(B_TRANSLATE("Not an audio output yet: restart "
			"the media services"));
		fAudioOutputButton->SetEnabled(false);
		fVolumeSlider->SetEnabled(false);
		return;
	}

	bool isOutput = info->GetBool("current", false);
	fAudioStatus->SetText(isOutput ? B_TRANSLATE("The audio output of the "
		"system") : B_TRANSLATE("Not the audio output"));
	fAudioOutputButton->SetEnabled(!isOutput);

	float percent;
	bool known = info->FindFloat("percent", &percent) == B_OK;
	fVolumeSlider->SetEnabled(known);
	// not while the slider is moved: the old value would come back
	if (known && !fVolumeSent && system_time() - fVolumeTouched > 1500000)
		fVolumeSlider->SetValue((int32)(percent + 0.5f));
}


void
DeviceWindow::_UseAsAudioOutput()
{
	if (!fInfoKnown) {
		// the output is named after the device: wait for its name
		fUseAsOutput = true;
		return;
	}
	_AskAudioWorker(kMsgWorkAudioOutput);
}


/*!	One volume at a time, and the last one once that is set: a node that
	hangs must not let the messages of a moving slider fill the port of the
	worker, which would block the window.
*/
void
DeviceWindow::_SetSpeakerVolume(float percent)
{
	fVolumeWaiting = fVolumeSent;
	if (fVolumeSent)
		return;

	BMessage request(kMsgWorkVolume);
	request.AddString("name", fName);
	request.AddFloat("percent", percent);
	fVolumeSent = fAudioWorker.SendMessage(&request) == B_OK;
}


/*!	Has the audio output of the device looked at, or used. By a worker of its
	own: the media kit waits up to 15 s for each answer of a node that hangs,
	and connecting or forgetting the device must not wait behind it.
*/
void
DeviceWindow::_AskAudioWorker(uint32 what)
{
	BMessage request(what);
	request.AddString("name", fName);
	fAudioWorker.SendMessage(&request);
}


void
DeviceWindow::_Connect(bool connect)
{
	BMessage request(kMsgWorkConnect);
	request.AddBool("connect", connect);
	fWorker.SendMessage(&request);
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
	// not waited for here: the window goes on meanwhile
	alert->Go(new BInvoker(new BMessage(kMsgForgetConfirmed), this));
}


void
DeviceWindow::_ForgetDone(status_t status)
{
	if (status != B_OK) {
		BString text(B_TRANSLATE("%device% could not be forgotten: %error%"));
		text.ReplaceFirst("%device%", fName);
		text.ReplaceFirst("%error%", strerror(status));
		BAlert* alert = new BAlert(B_TRANSLATE("Forget the device"),
			text.String(), B_TRANSLATE("OK"), NULL, NULL, B_WIDTH_AS_USUAL,
			B_WARNING_ALERT);
		alert->SetFlags(alert->Flags() | B_CLOSE_ON_ESCAPE);
		alert->Go(NULL);
		return;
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
