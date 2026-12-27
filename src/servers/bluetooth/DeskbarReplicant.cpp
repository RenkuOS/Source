/*
 * Copyright 2009-2021, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Weirauch, dev@m-phasis.de
 */


#include "DeskbarReplicant.h"

#include <Alert.h>
#include <Application.h>
#include <Bitmap.h>
#include <Catalog.h>
#include <Deskbar.h>
#include <IconUtils.h>
#include <MediaRoster.h>
#include <MenuItem.h>
#include <Message.h>
#include <MessageRunner.h>
#include <Messenger.h>
#include <PopUpMenu.h>
#include <Resources.h>
#include <Roster.h>
#include <String.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetoothserver_p.h>


extern "C" _EXPORT BView *instantiate_deskbar_item(float maxWidth, float maxHeight);
status_t our_image(image_info& image);

const uint32 kMsgOpenBluetoothPreferences = 'obtp';
const uint32 kMsgQuitBluetoothServer = 'qbts';
const uint32 kMsgPollConnections = 'pbtc';
const uint32 kMsgDeviceInfo = 'dinf';
const uint32 kMsgDeviceAudioOutput = 'daud';
const uint32 kMsgDeviceDisconnect = 'ddsc';

const char* kDeskbarItemName = "BluetoothServerReplicant";
const char* kClassName = "DeskbarReplicant";


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "BluetoothReplicant"


namespace {


/*!	The output the Bluetooth audio media add-on made of the device, which it
	names after it.
*/
bool
bluetooth_audio_output(const char* deviceName, media_node* _node)
{
	BMediaRoster* roster = BMediaRoster::Roster();
	if (roster == NULL)
		return false;

	BString name;
	name.SetToFormat("%s (Bluetooth)", deviceName);
	live_node_info live[32];
	int32 count = 32;
	media_format format;
	format.type = B_MEDIA_RAW_AUDIO;
	if (roster->GetLiveNodes(live, &count, &format, NULL, NULL,
			B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT) != B_OK) {
		return false;
	}
	for (int32 i = 0; i < count; i++) {
		if (name == live[i].name) {
			*_node = live[i].node;
			return true;
		}
	}
	return false;
}


bool
is_audio_output(const media_node& node)
{
	BMediaRoster* roster = BMediaRoster::Roster();
	media_node current;
	if (roster == NULL || roster->GetAudioOutput(&current) != B_OK)
		return false;
	bool isOutput = current.node == node.node;
	roster->ReleaseNode(current);
	return isOutput;
}


/*!	Where the sound goes when the speakers stop being the output: the first
	output that is not Bluetooth speakers (the sound card), else any other.
*/
bool
other_audio_output(const media_node& node, media_node* _other)
{
	BMediaRoster* roster = BMediaRoster::Roster();
	live_node_info live[32];
	int32 count = 32;
	media_format format;
	format.type = B_MEDIA_RAW_AUDIO;
	if (roster == NULL || roster->GetLiveNodes(live, &count, &format, NULL,
			NULL, B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT) != B_OK) {
		return false;
	}
	int32 found = -1;
	for (int32 i = 0; i < count; i++) {
		if (live[i].node.node == node.node)
			continue;
		if (!BString(live[i].name).EndsWith(" (Bluetooth)")) {
			found = i;
			break;
		}
		if (found < 0)
			found = i;
	}
	if (found < 0)
		return false;
	*_other = live[found].node;
	return true;
}


/*!	Makes the speakers the audio output, or no longer: in a thread of its
	own, as the media server may take a moment and the Deskbar waits for
	nobody. The speakers stay connected either way.
*/
status_t
toggle_audio_output(void* data)
{
	BString* deviceName = (BString*)data;
	media_node node;
	if (bluetooth_audio_output(deviceName->String(), &node)) {
		BMediaRoster* roster = BMediaRoster::Roster();
		if (!is_audio_output(node))
			roster->SetAudioOutput(node);
		else {
			media_node other;
			if (other_audio_output(node, &other))
				roster->SetAudioOutput(other);
		}
	}
	delete deviceName;
	return B_OK;
}


}	// namespace


//	#pragma mark -


DeskbarReplicant::DeskbarReplicant(BRect frame, int32 resizingMode)
	: BView(frame, kDeskbarItemName, resizingMode,
		B_WILL_DRAW | B_TRANSPARENT_BACKGROUND | B_FRAME_EVENTS)
{
	_Init();
}


DeskbarReplicant::DeskbarReplicant(BMessage* archive)
	: BView(archive)
{
	_Init();
}


DeskbarReplicant::~DeskbarReplicant()
{
}


void
DeskbarReplicant::_Init()
{
	fIcon = NULL;
	fPoll = NULL;

	image_info info;
	if (our_image(info) != B_OK)
		return;

	BFile file(info.name, B_READ_ONLY);
	if (file.InitCheck() < B_OK)
		return;

	BResources resources(&file);
	if (resources.InitCheck() < B_OK)
		return;

	size_t size;
	const void* data = resources.LoadResource(B_VECTOR_ICON_TYPE,
		"tray_icon", &size);
	if (data != NULL) {
		BBitmap* icon = new BBitmap(Bounds(), B_RGBA32);
		if (icon->InitCheck() == B_OK
			&& BIconUtils::GetVectorIcon((const uint8 *)data,
				size, icon) == B_OK) {
			fIcon = icon;
		} else
			delete icon;
	}
}


DeskbarReplicant *
DeskbarReplicant::Instantiate(BMessage* archive)
{
	if (!validate_instantiation(archive, kClassName))
		return NULL;

	return new DeskbarReplicant(archive);
}


status_t
DeskbarReplicant::Archive(BMessage* archive, bool deep) const
{
	status_t status = BView::Archive(archive, deep);
	if (status == B_OK)
		status = archive->AddString("add_on", BLUETOOTH_SIGNATURE);
	if (status == B_OK)
		status = archive->AddString("class", kClassName);

	return status;
}


void
DeskbarReplicant::AttachedToWindow()
{
	BView::AttachedToWindow();
	AdoptParentColors();

	if (ViewUIColor() == B_NO_COLOR)
		SetLowColor(ViewColor());
	else
		SetLowUIColor(ViewUIColor());

	// the connected devices change the icon: ask the server now and then,
	// without waiting for its answer
	BMessage poll(kMsgPollConnections);
	fPoll = new BMessageRunner(BMessenger(this), &poll, 2000000);
	_AskConnectedDevices();
}


void
DeskbarReplicant::DetachedFromWindow()
{
	delete fPoll;
	fPoll = NULL;
	BView::DetachedFromWindow();
}


void
DeskbarReplicant::_AskConnectedDevices()
{
	BMessage request(BT_MSG_GET_CONNECTED_DEVICES);
	BMessenger(BLUETOOTH_SIGNATURE).SendMessage(&request, this);
}


void
DeskbarReplicant::Draw(BRect updateRect)
{
	if (!fIcon) {
		/* At least display something... */
		rgb_color lowColor = LowColor();
		SetLowColor(0, 113, 187, 255);
		FillRoundRect(Bounds().InsetBySelf(3.f, 0.f), 5.f, 7.f, B_SOLID_LOW);
		SetLowColor(lowColor);
	} else {
		SetDrawingMode(B_OP_ALPHA);
		DrawBitmap(fIcon);
		SetDrawingMode(B_OP_COPY);
	}
}


void
DeskbarReplicant::MessageReceived(BMessage* msg)
{
	switch (msg->what) {
		case kMsgOpenBluetoothPreferences:
			be_roster->Launch(BLUETOOTH_APP_SIGNATURE);
			break;

		case kMsgQuitBluetoothServer:
			_QuitBluetoothServer();
			break;

		case kMsgPollConnections:
			_AskConnectedDevices();
			break;

		case kMsgDeviceAudioOutput:
		{
			media_node node;
			if (bluetooth_audio_output(msg->GetString("name", ""), &node)) {
				BString* name = new BString(msg->GetString("name", ""));
				thread_id thread = spawn_thread(toggle_audio_output,
					"bluetooth audio output", B_NORMAL_PRIORITY, name);
				if (thread < 0 || resume_thread(thread) != B_OK)
					delete name;
				break;
			}
			// no output for it yet: the preferences tell what to do
		}
			// fall through
		case kMsgDeviceInfo:
		{
			// the preferences show the device, and do the action
			BMessage show(BT_MSG_SHOW_DEVICE);
			show.AddString("address", msg->GetString("address", ""));
			if (msg->what == kMsgDeviceAudioOutput)
				show.AddString("action", "audio output");
			if (be_roster->IsRunning(BLUETOOTH_APP_SIGNATURE))
				BMessenger(BLUETOOTH_APP_SIGNATURE).SendMessage(&show);
			else
				be_roster->Launch(BLUETOOTH_APP_SIGNATURE, &show);
			break;
		}

		case kMsgDeviceDisconnect:
		{
			bdaddr_t address = bdaddrUtils::FromString(
				msg->GetString("address", ""));
			// To the server directly: the kit would make a LocalDevice each
			// time, which cannot be deleted.
			BMessage request(BT_REQ_DISCONNECT);
			request.AddInt32("hci_id", msg->GetInt32("hci_id", -1));
			request.AddData("bdaddr", B_ANY_TYPE, &address, sizeof(bdaddr_t));
			request.AddUInt8("reason", BT_REMOTE_USER_ENDED_CONNECTION);
			BMessenger(BLUETOOTH_SIGNATURE).SendMessage(&request);
			_AskConnectedDevices();
			break;
		}

		case BT_MSG_GET_CONNECTED_DEVICES:
		{
			int32 after = 0;
			msg->GetInfo("name", NULL, &after);
			fConnected = *msg;

			BString tip(B_TRANSLATE("Bluetooth"));
			const char* name;
			for (int32 i = 0; fConnected.FindString("name", i, &name) == B_OK;
					i++) {
				tip << "\n" << (name[0] != '\0' ? name
					: B_TRANSLATE("Unnamed device"));
			}
			if (after == 0)
				tip << "\n" << B_TRANSLATE("No device connected");
			SetToolTip(tip.String());

			break;
		}

		default:
			BView::MessageReceived(msg);
	}
}


void
DeskbarReplicant::MouseDown(BPoint where)
{
	_ShowMenu(where);
}


void
DeskbarReplicant::_ShowMenu(BPoint where)
{
	BPopUpMenu* menu = new BPopUpMenu(B_EMPTY_STRING, false, false);

	// the connected devices on top, each with what can be done with it
	const char* name;
	for (int32 i = 0; fConnected.FindString("name", i, &name) == B_OK; i++) {
		BString label(name[0] != '\0' ? name : B_TRANSLATE("Unnamed device"));
		int32 battery = fConnected.GetInt32("battery", i, -1);
		if (battery >= 0)
			label << " \xC2\xB7 " << battery << "%";
		const char* address = fConnected.GetString("address", i, "");

		BMenu* deviceMenu = new BMenu(label.String());
		BMessage* info = new BMessage(kMsgDeviceInfo);
		info->AddString("address", address);
		deviceMenu->AddItem(new BMenuItem(B_TRANSLATE("Details" B_UTF8_ELLIPSIS),
			info));
		// speakers: by their services, or by the output the Bluetooth audio
		// add-on made of them (the services of a device that connected by
		// itself may not be read yet)
		media_node node;
		bool hasOutput = bluetooth_audio_output(name, &node);
		if (hasOutput || fConnected.GetBool("audio sink", i, false)) {
			// marked while it is the output: a click takes the sound to the
			// sound card and back, the speakers stay connected
			BMessage* output = new BMessage(kMsgDeviceAudioOutput);
			output->AddString("name", name);
			output->AddString("address", address);
			BMenuItem* item = new BMenuItem(
				B_TRANSLATE("Use as audio output"), output);
			item->SetMarked(hasOutput && is_audio_output(node));
			deviceMenu->AddItem(item);
		}
		deviceMenu->AddSeparatorItem();
		BMessage* disconnect = new BMessage(kMsgDeviceDisconnect);
		disconnect->AddString("address", address);
		disconnect->AddInt32("hci_id", fConnected.GetInt32("hci_id", i, -1));
		deviceMenu->AddItem(new BMenuItem(B_TRANSLATE("Disconnect"),
			disconnect));
		deviceMenu->SetTargetForItems(this);
		menu->AddItem(deviceMenu);
	}
	if (menu->CountItems() == 0) {
		BMenuItem* item = new BMenuItem(B_TRANSLATE("No device connected"),
			NULL);
		item->SetEnabled(false);
		menu->AddItem(item);
	}
	menu->AddSeparatorItem();

	menu->AddItem(new BMenuItem(B_TRANSLATE("Settings" B_UTF8_ELLIPSIS),
		new BMessage(kMsgOpenBluetoothPreferences)));

	menu->AddItem(new BMenuItem(B_TRANSLATE("Quit"),
		new BMessage(kMsgQuitBluetoothServer)));

	menu->SetTargetForItems(this);
	ConvertToScreen(&where);
	menu->Go(where, true, true, true);

	delete menu;
}


void
DeskbarReplicant::_QuitBluetoothServer()
{
	if (!be_roster->IsRunning(BLUETOOTH_SIGNATURE)) {
		// The server isn't running, so remove ourself
		BDeskbar deskbar;
		deskbar.RemoveItem(kDeskbarItemName);

		return;
	}
	status_t status = BMessenger(BLUETOOTH_SIGNATURE).SendMessage(
		B_QUIT_REQUESTED);
	if (status < B_OK) {
		_ShowErrorAlert(B_TRANSLATE("Stopping the Bluetooth server failed."),
			status);
	}
}


void
DeskbarReplicant::_ShowErrorAlert(BString msg, status_t status)
{
	BString error = B_TRANSLATE("Error: %status%");
	error.ReplaceFirst("%status%", strerror(status));
	msg << "\n\n" << error;
	BAlert* alert = new BAlert(B_TRANSLATE("Bluetooth error"), msg.String(),
		B_TRANSLATE("OK"));
	alert->SetFlags(alert->Flags() | B_CLOSE_ON_ESCAPE);
	alert->Go(NULL);
}


//	#pragma mark -


extern "C" _EXPORT BView *
instantiate_deskbar_item(float maxWidth, float maxHeight)
{
	return new DeskbarReplicant(BRect(0, 0, maxHeight - 1, maxHeight - 1),
		B_FOLLOW_NONE);
}


//	#pragma mark -


status_t
our_image(image_info& image)
{
	int32 cookie = 0;
	while (get_next_image_info(B_CURRENT_TEAM, &cookie, &image) == B_OK) {
		if ((char *)our_image >= (char *)image.text
			&& (char *)our_image <= (char *)image.text + image.text_size)
			return B_OK;
	}

	return B_ERROR;
}
