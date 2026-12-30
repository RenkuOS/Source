/*
 * Copyright 2014-2015 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 */


#include "DNSSettingsView.h"

#include <string.h>
#include <sys/socket.h>

#include <Alert.h>
#include <Button.h>
#include <Catalog.h>
#include <ControlLook.h>
#include <LayoutBuilder.h>
#include <ListView.h>
#include <MenuField.h>
#include <MenuItem.h>
#include <Messenger.h>
#include <PopUpMenu.h>
#include <SeparatorView.h>
#include <ScrollView.h>
#include <StringView.h>
#include <TextControl.h>

#include <NetServer.h>

#include "IPAddressControl.h"
#include "ResolverFile.h"


static const int32 kMsgAddServer = 'adds';
static const int32 kMsgDeleteServer = 'dels';
static const int32 kMsgSelectServer = 'sels';
static const int32 kMsgMoveUp = 'mvup';
static const int32 kMsgMoveDown = 'mvdn';
static const int32 kMsgApply = 'aply';
static const int32 kMsgSetMode = 'smod';

static const bigtime_t kNetServerTimeout = 1000000;


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "DNSSettingsView"


DNSSettingsView::DNSSettingsView(BNetworkSettingsItem* item)
	:
	BView("dns", 0),
	fItem(item),
	fApplied(false)
{
	BStringView* titleView = new BStringView("title",
		B_TRANSLATE("DNS settings"));
	titleView->SetFont(be_bold_font);
	titleView->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	fModePopUpMenu = new BPopUpMenu("modes");
	fModePopUpMenu->AddItem(new BMenuItem(B_TRANSLATE("Automatic"),
		new BMessage(kMsgSetMode)));
	fModePopUpMenu->AddItem(new BMenuItem(B_TRANSLATE("Static"),
		new BMessage(kMsgSetMode)));
	BMenuField* modeField = new BMenuField(B_TRANSLATE("Mode:"),
		fModePopUpMenu);
	modeField->SetToolTip(B_TRANSLATE("Whether the network provides the DNS "
		"servers, or only the ones entered here are used"));

	fServerListView = new BListView("nameservers");
	fServerListView->SetSelectionMessage(new BMessage(kMsgSelectServer));
	const char* serverLabel = B_TRANSLATE("Server:");
	fTextControl = new IPAddressControl(AF_UNSPEC, serverLabel, "server");
	fTextControl->SetExplicitMinSize(BSize(fTextControl->StringWidth("5") * 16
		+ fTextControl->StringWidth(serverLabel), B_SIZE_UNSET));

	fAddButton = new BButton(B_TRANSLATE("Add"), new BMessage(kMsgAddServer));
	fAddButton->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
	fUpButton = new BButton(B_TRANSLATE("Move up"), new BMessage(kMsgMoveUp));
	fUpButton->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
	fUpButton->SetEnabled(false);
	fDownButton = new BButton(B_TRANSLATE("Move down"),
		new BMessage(kMsgMoveDown));
	fDownButton->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
	fDownButton->SetEnabled(false);
	fRemoveButton = new BButton(B_TRANSLATE("Remove"),
		new BMessage(kMsgDeleteServer));
	fRemoveButton->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));
	fRemoveButton->SetEnabled(false);
	fDomain = new BTextControl(B_TRANSLATE("Domain:"), "", NULL);
	fApplyButton = new BButton(B_TRANSLATE("Apply"), new BMessage(kMsgApply));

	float spacing = be_control_look->DefaultItemSpacing();

	BGridView* serviceGridView = new BGridView();
	BLayoutBuilder::Grid<>(serviceGridView)
		.Add(fTextControl, 0, 0)
		.Add(fAddButton, 1, 0)
		.Add(new BScrollView("scroll", fServerListView, 0, false, true),
			0, 1, 1, 3)
		.Add(fUpButton, 1, 1)
		.Add(fDownButton, 1, 2)
		.Add(fRemoveButton, 1, 3)
		.SetColumnWeight(0, 10.f);

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.Add(titleView)
		.AddGroup(B_HORIZONTAL)
			.Add(modeField)
			.AddGlue()
		.End()
		.Add(serviceGridView)
		.Add(new BSeparatorView(B_HORIZONTAL))
		.Add(fDomain)
		.AddStrut(spacing)
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(fApplyButton);

	BString path;
	if (ResolverFile::GetPath(path) == B_OK)
		ResolverFile::Read(path, fOriginalText);
	_Load();
}


DNSSettingsView::~DNSSettingsView()
{
}


status_t
DNSSettingsView::Revert()
{
	if (!fApplied)
		return B_OK;

	ResolverFile file;
	file.SetTo(fOriginalText);

	status_t status = _Write(fOriginalText);
	if (status == B_OK && !file.IsStatic()
		&& (file.IsFromNetServer() || file.Servers().IsEmpty())) {
		// The network may have changed since the file was written. Servers
		// that are not from net_server must stay, as it would remove them.
		status = _UpdateResolver();
	}
	_Load();

	if (status == B_OK) {
		fApplied = false;
		fItem->NotifySettingsUpdated();
	} else
		_ShowSaveError(status);
	return status;
}


bool
DNSSettingsView::IsRevertable() const
{
	return fApplied;
}


void
DNSSettingsView::AttachedToWindow()
{
	fModePopUpMenu->SetTargetForItems(this);
	fServerListView->SetTarget(this);
	fAddButton->SetTarget(this);
	fUpButton->SetTarget(this);
	fDownButton->SetTarget(this);
	fRemoveButton->SetTarget(this);
	fApplyButton->SetTarget(this);
}


void
DNSSettingsView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgSetMode:
		case kMsgSelectServer:
			_UpdateControls();
			break;

		case kMsgAddServer:
			_AddServer();
			break;

		case kMsgDeleteServer:
			delete fServerListView->RemoveItem(
				fServerListView->CurrentSelection());
			_UpdateControls();
			break;

		case kMsgMoveUp:
		{
			int index = fServerListView->CurrentSelection();
			if (index > 0)
				fServerListView->SwapItems(index, index - 1);
			_UpdateControls();
			break;
		}
		case kMsgMoveDown:
		{
			int index = fServerListView->CurrentSelection();
			if (index >= 0 && index < fServerListView->CountItems() - 1)
				fServerListView->SwapItems(index, index + 1);
			_UpdateControls();
			break;
		}
		case kMsgApply:
			_Apply();
			break;

		default:
			BView::MessageReceived(message);
			break;
	}
}


/*!	Shows the current contents of the resolver file. */
void
DNSSettingsView::_Load()
{
	BString path;
	BString text;
	if (ResolverFile::GetPath(path) == B_OK)
		ResolverFile::Read(path, text);
			// without a file, the list is empty and the mode automatic

	ResolverFile file;
	file.SetTo(text);

	while (!fServerListView->IsEmpty())
		delete fServerListView->RemoveItem(fServerListView->CountItems() - 1);
	for (int32 i = 0; i < file.Servers().CountStrings(); i++) {
		fServerListView->AddItem(
			new BStringItem(file.Servers().StringAt(i)));
	}

	fDomain->SetText(file.Domain());
	fModePopUpMenu->ItemAt(file.IsStatic() ? 1 : 0)->SetMarked(true);

	_UpdateControls();
}


/*!	Writes the settings to the resolver file, unless they are invalid. */
void
DNSSettingsView::_Apply()
{
	bool isStatic = _IsStatic();
	if (isStatic && fServerListView->IsEmpty()) {
		_ShowError(B_TRANSLATE("Please add at least one server, or choose the "
			"automatic mode."));
		return;
	}
	if (isStatic && !ResolverFile::IsValidDomain(fDomain->Text())) {
		_ShowError(B_TRANSLATE("The domain is invalid."));
		fDomain->MakeFocus(true);
		return;
	}

	BString path;
	BString text;
	BStringList removedServers;
	status_t status = ResolverFile::GetPath(path);
	if (status == B_OK) {
		status = ResolverFile::Read(path, text);
		if (status == B_ENTRY_NOT_FOUND)
			status = B_OK;
	}

	if (status == B_OK) {
		// Start with the current file to keep the lines not shown here
		ResolverFile file;
		file.SetTo(text);
		file.SetStatic(isStatic);

		BStringList servers;
		for (int32 i = 0; i < fServerListView->CountItems(); i++) {
			servers.Add(static_cast<BStringItem*>(
				fServerListView->ItemAt(i))->Text());
		}
		file.SetServers(servers);
		file.SetDomain(fDomain->Text());
		removedServers = file.InvalidServers();

		status = _Write(file.ToString());
	}

	if (status != B_OK) {
		_ShowSaveError(status);
		return;
	}

	// From here on, the file has changed, even if net_server reports an error
	fApplied = true;
	if (!isStatic)
		status = _UpdateResolver();
	_Load();
	fItem->NotifySettingsUpdated();

	if (status != B_OK)
		_ShowSaveError(status);
	else if (!isStatic && fServerListView->IsEmpty()) {
		_ShowError(B_TRANSLATE("No DNS servers are set yet. The network may "
			"provide them later. To enter your own, choose the static mode."));
	} else if (isStatic && !removedServers.IsEmpty()) {
		BString error(B_TRANSLATE("These entries are not addresses of DNS "
			"servers and have been removed:"));
		error << "\n\n" << removedServers.Join("\n");
		_ShowError(error);
	}
}


status_t
DNSSettingsView::_Write(const BString& text)
{
	BString path;
	status_t status = ResolverFile::GetPath(path);
	if (status == B_OK)
		status = ResolverFile::Write(path, text);
	return status;
}


/*!	Lets net_server fill in the servers it knows. If it is not running, or too
	busy, it does that when it next writes the file.
*/
status_t
DNSSettingsView::_UpdateResolver()
{
	BMessage update(kMsgUpdateResolver);
	BMessage reply;
	BMessenger netServer(kNetServerSignature);
	status_t status = netServer.SendMessage(&update, &reply,
		kNetServerTimeout, kNetServerTimeout);

	int32 result;
	if (status == B_OK && reply.FindInt32("status", &result) == B_OK)
		return result;
	return B_OK;
}


void
DNSSettingsView::_AddServer()
{
	BString server(fTextControl->Text());
	server.Trim();

	if (!ResolverFile::IsValidServer(server)) {
		fTextControl->MarkAsInvalid(true);
		_ShowError(B_TRANSLATE("This is not the address of a DNS server. "
			"Please enter a complete IPv4 or IPv6 address."));
		fTextControl->MakeFocus(true);
		return;
	}

	for (int32 i = 0; i < fServerListView->CountItems(); i++) {
		BStringItem* item
			= static_cast<BStringItem*>(fServerListView->ItemAt(i));
		if (server.ICompare(item->Text()) == 0) {
			// It is already there
			fServerListView->Select(i);
			return;
		}
	}

	fServerListView->AddItem(new BStringItem(server));
	fTextControl->SetText("");
	_UpdateControls();
}


bool
DNSSettingsView::_IsStatic() const
{
	return fModePopUpMenu->ItemAt(1)->IsMarked();
}


void
DNSSettingsView::_UpdateControls()
{
	bool isStatic = _IsStatic();
	int32 index = fServerListView->CurrentSelection();

	fTextControl->SetEnabled(isStatic);
	fAddButton->SetEnabled(isStatic);
	fDomain->SetEnabled(isStatic);
	fRemoveButton->SetEnabled(isStatic && index >= 0);
	fUpButton->SetEnabled(isStatic && index > 0);
	fDownButton->SetEnabled(isStatic && index >= 0
		&& index < fServerListView->CountItems() - 1);
}


void
DNSSettingsView::_ShowError(const char* text)
{
	BAlert* alert = new BAlert(B_TRANSLATE("DNS settings"), text,
		B_TRANSLATE("OK"));
	alert->Go(NULL);
}


void
DNSSettingsView::_ShowSaveError(status_t status)
{
	BString error;
	error.SetToFormat(B_TRANSLATE("Could not save the DNS settings: %s"),
		strerror(status));
	_ShowError(error);
}
