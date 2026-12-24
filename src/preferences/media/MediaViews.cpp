/*
 * Copyright 2003-2011, Haiku.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Sikosis
 *		Jérôme Duval
 */


#include "MediaViews.h"

#include <Alert.h>
#include <AutoDeleter.h>
#include <Box.h>
#include <Button.h>
#include <Catalog.h>
#include <CheckBox.h>
#include <Deskbar.h>
#include <Entry.h>
#include <LayoutBuilder.h>
#include <Locale.h>
#include <MediaAddOn.h>
#include <MediaRoster.h>
#include <MenuField.h>
#include <ParameterWeb.h>
#include <PopUpMenu.h>
#include <String.h>
#include <StringView.h>
#include <TextView.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "MediaWindow.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Media views"

#define MEDIA_DEFAULT_INPUT_CHANGE 'dich'
#define MEDIA_DEFAULT_OUTPUT_CHANGE 'doch'
#define MEDIA_SHOW_HIDE_VOLUME_CONTROL 'shvc'
#define MEDIA_SHOW_SINGLE_CHANNELS 'shsc'
#define MEDIA_MONO_OUTPUT_CHANGED 'mnoc'


// The mixer's "Single-channel output plays:" parameter,
// PARAM_ETC(100) in src/add-ons/media/media-add-ons/mixer/AudioMixer.cpp.
// Its values are MONO_OUTPUT_SUM, _LEFT and _RIGHT (MixerSettings.h).
static const int32 kMixerMonoOutputParameter = (100 << 16) | 0x4;


// Reads the mixer's mono output setting into *value, or sets it to *value.
static status_t
mixer_mono_output(int32* value, bool set)
{
	BMediaRoster* roster = BMediaRoster::Roster();
	media_node mixer;
	status_t status = roster->GetAudioMixer(&mixer);
	if (status != B_OK)
		return status;

	BParameterWeb* web = NULL;
	status = roster->GetParameterWebFor(mixer, &web);
	if (status == B_OK) {
		status = B_NAME_NOT_FOUND;
		for (int32 i = 0; i < web->CountParameters(); i++) {
			BParameter* parameter = web->ParameterAt(i);
			if (parameter->ID() != kMixerMonoOutputParameter
				|| parameter->Type() != BParameter::B_DISCRETE_PARAMETER) {
				continue;
			}
			if (set) {
				status = parameter->SetValue(value, sizeof(int32),
					system_time());
			} else {
				size_t size = sizeof(int32);
				bigtime_t when;
				status = parameter->GetValue(value, &size, &when);
			}
			break;
		}
		delete web;
	}
	roster->ReleaseNode(mixer);
	return status;
}


SettingsView::SettingsView()
	:
	BGroupView(B_VERTICAL, B_USE_DEFAULT_SPACING),
	fInputMenu(NULL),
	fOutputMenu(NULL)
{
	// input menu
	fInputMenu = new BPopUpMenu(B_TRANSLATE_ALL("<none>",
		"VideoInputMenu", "Used when no video input is available"));
	fInputMenu->SetLabelFromMarked(true);

	// output menu
	fOutputMenu = new BPopUpMenu(B_TRANSLATE_ALL("<none>",
		"VideoOutputMenu", "Used when no video output is available"));
	fOutputMenu->SetLabelFromMarked(true);
}


BButton*
SettingsView::MakeRestartButton()
{
	return new BButton("restartButton",
		B_TRANSLATE("Restart media services"),
		new BMessage(ML_RESTART_MEDIA_SERVER));
}



void
SettingsView::AddInputNodes(NodeList& list)
{
	_EmptyMenu(fInputMenu);

	BMessage message(MEDIA_DEFAULT_INPUT_CHANGE);
	_PopulateMenu(fInputMenu, list, message);
}


void
SettingsView::AddOutputNodes(NodeList& list)
{
	_EmptyMenu(fOutputMenu);

	BMessage message(MEDIA_DEFAULT_OUTPUT_CHANGE);
	_PopulateMenu(fOutputMenu, list, message);
}


void
SettingsView::SetDefaultInput(const dormant_node_info* info)
{
	_ClearMenuSelection(fInputMenu);
	NodeMenuItem* item = _FindNodeItem(fInputMenu, info);
	if (item)
		item->SetMarked(true);
}


void
SettingsView::SetDefaultOutput(const dormant_node_info* info)
{
	_ClearMenuSelection(fOutputMenu);
	NodeMenuItem* item = _FindNodeItem(fOutputMenu, info);
	if (item)
		item->SetMarked(true);
}


void
SettingsView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case MEDIA_DEFAULT_INPUT_CHANGE:
		{
			int32 index;
			if (message->FindInt32("index", &index)!=B_OK)
				break;
			NodeMenuItem* item
				= static_cast<NodeMenuItem*>(fInputMenu->ItemAt(index));
			if (item == NULL)
				break;
			status_t status = _ChangeDefaultInput(item->NodeInfo());
			if (status != B_OK)
				_ChangeFailed(item->NodeInfo(), status);
			break;
		}
		case MEDIA_DEFAULT_OUTPUT_CHANGE:
		{
			int32 index;
			if (message->FindInt32("index", &index)!=B_OK)
				break;
			NodeMenuItem* item
				= static_cast<NodeMenuItem*>(fOutputMenu->ItemAt(index));
			if (item == NULL)
				break;
			status_t status = _ChangeDefaultOutput(item->NodeInfo());
			if (status != B_OK)
				_ChangeFailed(item->NodeInfo(), status);
			break;
		}
		default:
			BGroupView::MessageReceived(message);
	}
}


void
SettingsView::AttachedToWindow()
{
	BMessenger thisMessenger(this);
	fInputMenu->SetTargetForItems(thisMessenger);
	fOutputMenu->SetTargetForItems(thisMessenger);
}


MediaWindow*
SettingsView::_MediaWindow() const
{
	return static_cast<MediaWindow*>(Window());
}


status_t
SettingsView::_ChangeDefaultInput(const dormant_node_info* info)
{
	return B_NOT_SUPPORTED;
}


status_t
SettingsView::_ChangeDefaultOutput(const dormant_node_info* info)
{
	return B_NOT_SUPPORTED;
}


/*!	Returns the node of \a info, and instantiates it as a global node if it
	has none yet: a device that appeared after the media services started may
	not have one.
*/
status_t
SettingsView::_GetNode(const dormant_node_info* info, media_node* node)
{
	BMediaRoster* roster = BMediaRoster::Roster();
	media_node_id nodeID;
	int32 instanceCount = 1;

	status_t status = roster->GetInstancesFor(info->addon, info->flavor_id,
		&nodeID, &instanceCount);
	if (status != B_OK || instanceCount == 0)
		return roster->InstantiateDormantNode(*info, node, B_FLAVOR_IS_GLOBAL);
	return roster->GetNodeFor(nodeID, node);
}


void
SettingsView::_ChangeFailed(const dormant_node_info* info, status_t status)
{
	BString text(B_TRANSLATE("Could not make \"%device%\" the default:\n"
		"%error%"));
	text.ReplaceFirst("%device%", info->name);
	text.ReplaceFirst("%error%", strerror(status));

	BAlert* alert = new BAlert(B_TRANSLATE("Error"), text, B_TRANSLATE("OK"),
		NULL, NULL, B_WIDTH_AS_USUAL, B_STOP_ALERT);
	alert->Go(NULL);

	// The menu has marked the item already; show what is in use instead.
	Window()->PostMessage(ML_UPDATE_DEFAULTS);
}


void
SettingsView::_EmptyMenu(BMenu* menu)
{
	while (menu->CountItems() > 0)
		delete menu->RemoveItem((int32)0);
}


void
SettingsView::_PopulateMenu(BMenu* menu, NodeList& nodes,
	const BMessage& message)
{
	for (int32 i = 0; i < nodes.CountItems(); i++) {
		dormant_node_info* info = nodes.ItemAt(i);
		menu->AddItem(new NodeMenuItem(info, new BMessage(message)));
	}

	if (Window() != NULL)
		menu->SetTargetForItems(BMessenger(this));
}


NodeMenuItem*
SettingsView::_FindNodeItem(BMenu* menu, const dormant_node_info* nodeInfo)
{
	for (int32 i = 0; i < menu->CountItems(); i++) {
		NodeMenuItem* item = static_cast<NodeMenuItem*>(menu->ItemAt(i));
		const dormant_node_info* itemInfo = item->NodeInfo();
		if (itemInfo && itemInfo->addon == nodeInfo->addon
			&& itemInfo->flavor_id == nodeInfo->flavor_id) {
			return item;
		}
	}
	return NULL;
}


void
SettingsView::_ClearMenuSelection(BMenu* menu)
{
	for (int32 i = 0; i < menu->CountItems(); i++) {
		BMenuItem* item = menu->ItemAt(i);
		item->SetMarked(false);
	}
}


NodeMenuItem::NodeMenuItem(const dormant_node_info* info, BMessage* message,
	char shortcut, uint32 modifiers)
	:
	BMenuItem(info->name, message, shortcut, modifiers),
	fInfo(info)
{

}


status_t
NodeMenuItem::Invoke(BMessage* message)
{
	if (IsMarked())
		return B_OK;
	return BMenuItem::Invoke(message);
}


ChannelMenuItem::ChannelMenuItem(media_input* input, BMessage* message,
	char shortcut, uint32 modifiers)
	:
	BMenuItem(input->name, message, shortcut, modifiers),
	fInput(input)
{
}


ChannelMenuItem::~ChannelMenuItem()
{
	delete fInput;
}


int32
ChannelMenuItem::DestinationID()
{
	return fInput->destination.id;
}


media_input*
ChannelMenuItem::Input()
{
	return fInput;
}


status_t
ChannelMenuItem::Invoke(BMessage* message)
{
	if (IsMarked())
		return B_OK;
	return BMenuItem::Invoke(message);
}


AudioSettingsView::AudioSettingsView()
	:
	fChannelMenu(NULL),
	fVolumeCheckBox(NULL),
	fSingleChannelsCheckBox(NULL),
	fMonoMenu(NULL),
	fMonoMenuField(NULL),
	fHasChannelNode(false)
{
	BBox* defaultsBox = new BBox("defaults");
	defaultsBox->SetLabel(B_TRANSLATE("Defaults"));
	BGridView* defaultsGridView = new BGridView();

	BMenuField* inputMenuField = new BMenuField("inputMenuField",
		B_TRANSLATE("Audio input:"), InputMenu());

	BMenuField* outputMenuField = new BMenuField("outputMenuField",
		B_TRANSLATE("Audio output:"), OutputMenu());

	BLayoutBuilder::Grid<>(defaultsGridView)
		.SetInsets(B_USE_DEFAULT_SPACING, 0, B_USE_DEFAULT_SPACING,
			B_USE_DEFAULT_SPACING)
		.AddMenuField(inputMenuField, 0, 0, B_ALIGN_HORIZONTAL_UNSET, 1, 3, 1)
		.AddMenuField(outputMenuField, 0, 1)
		.AddMenuField(_MakeChannelMenu(), 2, 1)
		.Add(_MakeSingleChannelsCheckBox(), 2, 2, 2, 1)
		.AddMenuField(_MakeMonoMenu(), 2, 3);

	defaultsBox->AddChild(defaultsGridView);

	BLayoutBuilder::Group<>(this)
		.SetInsets(0, 0, 0, 0)
		.Add(defaultsBox)
		.AddGroup(B_HORIZONTAL)
			.Add(_MakeVolumeCheckBox())
			.AddGlue()
			.Add(MakeRestartButton())
			.End()
		.AddGlue();
}


void
AudioSettingsView::SetDefaultChannel(int32 channelID)
{
	for (int32 i = 0; i < fChannelMenu->CountItems(); i++) {
		ChannelMenuItem* item = _ChannelMenuItemAt(i);
		item->SetMarked(item->DestinationID() == channelID);
	}
	_UpdateMonoMenu();
}


void
AudioSettingsView::AttachedToWindow()
{
	SettingsView::AttachedToWindow();

	BMessenger thisMessenger(this);
	fChannelMenu->SetTargetForItems(thisMessenger);
	fVolumeCheckBox->SetTarget(thisMessenger);
	fSingleChannelsCheckBox->SetTarget(thisMessenger);
	fMonoMenu->SetTargetForItems(thisMessenger);
}


void
AudioSettingsView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case ML_DEFAULT_CHANNEL_CHANGED:
			{
				int32 index;
				if (message->FindInt32("index", &index) != B_OK)
					break;
				ChannelMenuItem* item = _ChannelMenuItemAt(index);

				if (item) {
					BMediaRoster* roster = BMediaRoster::Roster();
					roster->SetAudioOutput(*item->Input());
				} else
					fprintf(stderr, "ChannelMenuItem not found\n");
				_UpdateMonoMenu();
			}
			break;
		case MEDIA_SHOW_SINGLE_CHANNELS:
			if (fHasChannelNode)
				_FillChannelMenu(&fChannelNodeInfo);
			_UpdateMonoMenu();
			break;
		case MEDIA_MONO_OUTPUT_CHANGED:
		{
			int32 source;
			if (message->FindInt32("source", &source) == B_OK) {
				status_t status = mixer_mono_output(&source, true);
				if (status != B_OK) {
					fprintf(stderr, "Couldn't set the mixer's mono output: "
						"%s\n", strerror(status));
				}
			}
			_UpdateMonoMenu();
			break;
		}
		case MEDIA_SHOW_HIDE_VOLUME_CONTROL:
		{
			if (fVolumeCheckBox->Value() == B_CONTROL_ON)
				_ShowDeskbarVolumeControl();
			else
				_HideDeskbarVolumeControl();
			break;
		}

		default:
			SettingsView::MessageReceived(message);
	}
}


void
AudioSettingsView::SetDefaultInput(const dormant_node_info* info)
{
	SettingsView::SetDefaultInput(info);
	_MediaWindow()->UpdateInputListItem(MediaListItem::AUDIO_TYPE, info);
}


void
AudioSettingsView::SetDefaultOutput(const dormant_node_info* info)
{
	SettingsView::SetDefaultOutput(info);
	_MediaWindow()->UpdateOutputListItem(MediaListItem::AUDIO_TYPE, info);
	_FillChannelMenu(info);
}


status_t
AudioSettingsView::_ChangeDefaultInput(const dormant_node_info* info)
{
	media_node node;
	status_t status = _GetNode(info, &node);
	if (status == B_OK)
		status = BMediaRoster::Roster()->SetAudioInput(node);
	if (status == B_OK)
		SetDefaultInput(info);
	return status;
}


status_t
AudioSettingsView::_ChangeDefaultOutput(const dormant_node_info* info)
{
	media_node node;
	status_t status = _GetNode(info, &node);
	if (status == B_OK)
		status = BMediaRoster::Roster()->SetAudioOutput(node);
	if (status == B_OK)
		SetDefaultOutput(info);
	return status;
}


BMenuField*
AudioSettingsView::_MakeChannelMenu()
{
	fChannelMenu = new BPopUpMenu(B_TRANSLATE("<none>"));
	fChannelMenu->SetLabelFromMarked(true);
	BMenuField* channelMenuField = new BMenuField("channelMenuField",
		B_TRANSLATE("Channel:"), fChannelMenu);
	return channelMenuField;
}


BCheckBox*
AudioSettingsView::_MakeVolumeCheckBox()
{
	fVolumeCheckBox = new BCheckBox("volumeCheckBox",
		B_TRANSLATE("Show volume control on Deskbar"),
		new BMessage(MEDIA_SHOW_HIDE_VOLUME_CONTROL));

	if (BDeskbar().HasItem("MediaReplicant"))
		fVolumeCheckBox->SetValue(B_CONTROL_ON);

	return fVolumeCheckBox;
}


BCheckBox*
AudioSettingsView::_MakeSingleChannelsCheckBox()
{
	// Off at every start; the current default is listed anyway.
	fSingleChannelsCheckBox = new BCheckBox("singleChannelsCheckBox",
		B_TRANSLATE("Show single channels"),
		new BMessage(MEDIA_SHOW_SINGLE_CHANNELS));
	return fSingleChannelsCheckBox;
}


BMenuField*
AudioSettingsView::_MakeMonoMenu()
{
	static const struct {
		int32		source;
		const char*	label;
	} kSources[] = {
		// MONO_OUTPUT_SUM, _LEFT and _RIGHT in the mixer
		{ 0, B_TRANSLATE_MARK("Left and right, mixed") },
		{ 1, B_TRANSLATE_MARK("Left channel") },
		{ 2, B_TRANSLATE_MARK("Right channel") }
	};

	fMonoMenu = new BPopUpMenu(B_TRANSLATE("<none>"));
	fMonoMenu->SetLabelFromMarked(true);
	for (size_t i = 0; i < sizeof(kSources) / sizeof(kSources[0]); i++) {
		BMessage* message = new BMessage(MEDIA_MONO_OUTPUT_CHANGED);
		message->AddInt32("source", kSources[i].source);
		fMonoMenu->AddItem(new BMenuItem(B_TRANSLATE_NOCOLLECT(
			kSources[i].label), message));
	}

	fMonoMenuField = new BMenuField("monoMenuField",
		B_TRANSLATE("Mono output plays:"), fMonoMenu);
	fMonoMenuField->Hide();
	return fMonoMenuField;
}


// The mono output menu shows with the single channels, or while
// one is the default, and is only enabled while one is the default: the
// mixer's setting does nothing for a stereo output.
void
AudioSettingsView::_UpdateMonoMenu()
{
	ChannelMenuItem* item
		= static_cast<ChannelMenuItem*>(fChannelMenu->FindMarked());
	bool singleChannel = item != NULL
		&& item->Input()->format.type == B_MEDIA_RAW_AUDIO
		&& item->Input()->format.u.raw_audio.channel_count == 1;

	int32 source;
	bool known = mixer_mono_output(&source, false) == B_OK;
	for (int32 i = 0; i < fMonoMenu->CountItems(); i++) {
		BMenuItem* sourceItem = fMonoMenu->ItemAt(i);
		int32 itemSource;
		sourceItem->SetMarked(known
			&& sourceItem->Message()->FindInt32("source", &itemSource) == B_OK
			&& itemSource == source);
	}
	fMonoMenuField->SetEnabled(known && singleChannel);

	bool visible = singleChannel
		|| fSingleChannelsCheckBox->Value() == B_CONTROL_ON;
	if (visible && fMonoMenuField->IsHidden(fMonoMenuField))
		fMonoMenuField->Show();
	else if (!visible && !fMonoMenuField->IsHidden(fMonoMenuField))
		fMonoMenuField->Hide();
}


void
AudioSettingsView::_FillChannelMenu(const dormant_node_info* nodeInfo)
{
	_EmptyMenu(fChannelMenu);

	// Kept for refilling the menu when the single channels are shown.
	fHasChannelNode = nodeInfo != NULL;
	if (nodeInfo != NULL && nodeInfo != &fChannelNodeInfo)
		fChannelNodeInfo = *nodeInfo;
	if (!fHasChannelNode)
		return;

	BMediaRoster* roster = BMediaRoster::Roster();
	media_node node;
	status_t err = _GetNode(nodeInfo, &node);
	if (err == B_OK) {
		int32 inputCount = 4;
		media_input* inputs = new media_input[inputCount];
		BPrivate::ArrayDeleter<media_input> inputDeleter(inputs);

		while (true) {
			int32 realInputCount = 0;
			err = roster->GetAllInputsFor(node, inputs,
				inputCount, &realInputCount);
			if (realInputCount > inputCount) {
				inputCount *= 2;
				inputs = new media_input[inputCount];
				inputDeleter.SetTo(inputs);
			} else {
				inputCount = realInputCount;
				break;
			}
		}

		if (err == B_OK) {
			BMessage message(ML_DEFAULT_CHANNEL_CHANGED);

			// List each output once. A multi_audio node keeps a spare free
			// jack on every port that is connected, under the port's name,
			// so the mixer on "output 0" made a second "output 0". The
			// port's first jack comes first and keeps its id, so leave out
			// every input whose name an earlier one has, except the current
			// default. One-channel inputs are left out as well unless they
			// are to be shown, also except the default.
			bool showSingleChannels
				= fSingleChannelsCheckBox->Value() == B_CONTROL_ON;
			int32 defaultID = -1;
			media_node defaultNode;
			int32 id;
			BString name;
			if (roster->GetAudioOutput(&defaultNode, &id, &name) == B_OK
				&& defaultNode.node == node.node) {
				defaultID = id;
			}

			for (int32 i = 0; i < inputCount; i++) {
				if (inputs[i].destination.id != defaultID) {
					if (!showSingleChannels
						&& inputs[i].format.type == B_MEDIA_RAW_AUDIO
						&& inputs[i].format.u.raw_audio.channel_count == 1) {
						continue;
					}
					bool listed = false;
					for (int32 j = 0; j < fChannelMenu->CountItems(); j++) {
						if (strcmp(_ChannelMenuItemAt(j)->Input()->name,
								inputs[i].name) == 0) {
							listed = true;
							break;
						}
					}
					if (listed)
						continue;
				}

				media_input* input = new media_input();
				*input = inputs[i];
				ChannelMenuItem* channelItem = new ChannelMenuItem(input,
					new BMessage(message));
				fChannelMenu->AddItem(channelItem);

				// The default, when it is on this node: the menu is
				// refilled when the single channels are shown or hidden.
				if (channelItem->DestinationID()
						== (defaultID >= 0 ? defaultID : 0))
					channelItem->SetMarked(true);
			}
		}
	}

	if (Window())
		fChannelMenu->SetTargetForItems(BMessenger(this));
}


void
AudioSettingsView::_ShowDeskbarVolumeControl()
{
	BDeskbar deskbar;
	BEntry entry("/bin/desklink", true);
	int32 id;
	entry_ref ref;
	status_t status = entry.GetRef(&ref);
	if (status == B_OK)
		status = deskbar.AddItem(&ref, &id);

	if (status != B_OK) {
		fprintf(stderr, B_TRANSLATE(
			"Couldn't add volume control in Deskbar: %s\n"),
			strerror(status));
	}
}


void
AudioSettingsView::_HideDeskbarVolumeControl()
{
	BDeskbar deskbar;
	status_t status = deskbar.RemoveItem("MediaReplicant");
	if (status != B_OK) {
		fprintf(stderr, B_TRANSLATE(
			"Couldn't remove volume control in Deskbar: %s\n"),
			strerror(status));
	}
}


ChannelMenuItem*
AudioSettingsView::_ChannelMenuItemAt(int32 index)
{
	return static_cast<ChannelMenuItem*>(fChannelMenu->ItemAt(index));
}


VideoSettingsView::VideoSettingsView()
{
	BBox* defaultsBox = new BBox("defaults");
	defaultsBox->SetLabel(B_TRANSLATE("Defaults"));
	BGridView* defaultsGridView = new BGridView();

	BMenuField* inputMenuField = new BMenuField("inputMenuField",
		B_TRANSLATE("Video input:"), InputMenu());

	BMenuField* outputMenuField = new BMenuField("outputMenuField",
		B_TRANSLATE("Video output:"), OutputMenu());

	BLayoutBuilder::Grid<>(defaultsGridView)
		.SetInsets(B_USE_DEFAULT_SPACING, 0, B_USE_DEFAULT_SPACING,
			B_USE_DEFAULT_SPACING)
		.AddMenuField(inputMenuField, 0, 0)
		.AddMenuField(outputMenuField, 0, 1);

	defaultsBox->AddChild(defaultsGridView);

	BLayoutBuilder::Group<>(this)
		.SetInsets(0, 0, 0, 0)
		.Add(defaultsBox)
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(MakeRestartButton())
			.End()
		.AddGlue();
}


void
VideoSettingsView::SetDefaultInput(const dormant_node_info* info)
{
	SettingsView::SetDefaultInput(info);
	_MediaWindow()->UpdateInputListItem(MediaListItem::VIDEO_TYPE, info);
}


void
VideoSettingsView::SetDefaultOutput(const dormant_node_info* info)
{
	SettingsView::SetDefaultOutput(info);
	_MediaWindow()->UpdateOutputListItem(MediaListItem::VIDEO_TYPE, info);
}


status_t
VideoSettingsView::_ChangeDefaultInput(const dormant_node_info* info)
{
	media_node node;
	status_t status = _GetNode(info, &node);
	if (status == B_OK)
		status = BMediaRoster::Roster()->SetVideoInput(node);
	if (status == B_OK)
		SetDefaultInput(info);
	return status;
}


status_t
VideoSettingsView::_ChangeDefaultOutput(const dormant_node_info* info)
{
	media_node node;
	status_t status = _GetNode(info, &node);
	if (status == B_OK)
		status = BMediaRoster::Roster()->SetVideoOutput(node);
	if (status == B_OK)
		SetDefaultOutput(info);
	return status;
}
