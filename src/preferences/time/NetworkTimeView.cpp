/*
 * Copyright 2011-2014 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Axel Dörfler, axeld@pinc-software.de
 *		Hamish Morrison, hamish@lavabit.com
 *		John Scipione, jscipione@gmail.com
 */


#include "NetworkTimeView.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include <Alert.h>
#include <Button.h>
#include <Catalog.h>
#include <CheckBox.h>
#include <File.h>
#include <FindDirectory.h>
#include <Invoker.h>
#include <ListItem.h>
#include <ListView.h>
#include <Path.h>
#include <ScrollView.h>
#include <Size.h>
#include <TextControl.h>

#include "ntp.h"
#include "TimeMessages.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Time"


//	#pragma mark - Settings


Settings::Settings()
	:
	fMessage(kMsgNetworkTimeSettings)
{
	ResetToDefaults();
	if (Load() != B_OK)
		fOldMessage = fMessage;
}


Settings::~Settings()
{
	Save();
}


void
Settings::AddServer(const char* server)
{
	if (_GetStringByValue("server", server) == B_ERROR)
		fMessage.AddString("server", server);
}


const char*
Settings::GetServer(int32 index) const
{
	return fMessage.GetString("server", index, NULL);
}


void
Settings::RemoveServer(const char* server)
{
	int32 index = _GetStringByValue("server", server);
	if (index != B_ERROR) {
		fMessage.RemoveData("server", index);

		int32 count = 0;
		fMessage.GetInfo("server", NULL, &count);
		if (GetDefaultServer() >= count)
			SetDefaultServer(max_c(count - 1, 0));
	}
}


void
Settings::SetDefaultServer(int32 index)
{
	if (fMessage.ReplaceInt32("default server", index) != B_OK)
		fMessage.AddInt32("default server", index);
}


int32
Settings::GetDefaultServer() const
{
	// Older versions stored -1 when the last server was removed.
	return max_c(fMessage.GetInt32("default server", 0), 0);
}


void
Settings::SetTryAllServers(bool boolean)
{
	fMessage.SetBool("try all servers", boolean);
}


bool
Settings::GetTryAllServers() const
{
	return fMessage.GetBool("try all servers", false);
}


void
Settings::SetSynchronizeAtBoot(bool boolean)
{
	fMessage.SetBool("synchronize at boot", boolean);
}


bool
Settings::GetSynchronizeAtBoot() const
{
	return fMessage.GetBool("synchronize at boot", false);
}


void
Settings::GetServersToTry(BStringList& servers) const
{
	int32 defaultServer = GetDefaultServer();
	const char* server = GetServer(defaultServer);
	if (server != NULL)
		servers.Add(server);

	if (!GetTryAllServers())
		return;

	for (int32 index = 0; (server = GetServer(index)) != NULL; index++) {
		if (index != defaultServer)
			servers.Add(server);
	}
}


void
Settings::ResetServersToDefaults()
{
	fMessage.RemoveName("server");

	fMessage.AddString("server", "pool.ntp.org");
	fMessage.AddString("server", "de.pool.ntp.org");
	fMessage.AddString("server", "time.nist.gov");

	if (fMessage.ReplaceInt32("default server", 0) != B_OK)
		fMessage.AddInt32("default server", 0);
}


void
Settings::ResetToDefaults()
{
	fMessage.MakeEmpty();
	ResetServersToDefaults();

	fMessage.AddBool("synchronize at boot", true);
	fMessage.AddBool("try all servers", true);
}


void
Settings::Revert()
{
	fMessage = fOldMessage;
}


bool
Settings::SettingsChanged()
{
	ssize_t oldSize = fOldMessage.FlattenedSize();
	ssize_t newSize = fMessage.FlattenedSize();

	if (oldSize != newSize || oldSize < 0 || newSize < 0)
		return true;

	char* oldBytes = new (std::nothrow) char[oldSize];
	if (oldBytes == NULL)
		return true;

	fOldMessage.Flatten(oldBytes, oldSize);
	char* newBytes = new (std::nothrow) char[newSize];
	if (newBytes == NULL) {
		delete[] oldBytes;
		return true;
	}
	fMessage.Flatten(newBytes, newSize);

	int result = memcmp(oldBytes, newBytes, oldSize);

	delete[] oldBytes;
	delete[] newBytes;

	return result != 0;
}


status_t
Settings::Load()
{
	status_t status;

	BPath path;
	if ((status = _GetPath(path)) != B_OK)
		return status;

	BFile file(path.Path(), B_READ_ONLY);
	if ((status = file.InitCheck()) != B_OK)
		return status;

	BMessage load;
	if ((status = load.Unflatten(&file)) != B_OK)
		return status;

	if (load.what != kMsgNetworkTimeSettings)
		return B_BAD_TYPE;

	fMessage = load;
	fOldMessage = fMessage;
	return B_OK;
}


status_t
Settings::Save()
{
	status_t status;

	BPath path;
	if ((status = _GetPath(path)) != B_OK)
		return status;

	BFile file(path.Path(), B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if ((status = file.InitCheck()) != B_OK)
		return status;

	file.SetSize(0);

	return fMessage.Flatten(&file);
}


int32
Settings::_GetStringByValue(const char* name, const char* value)
{
	const char* string;
	for (int32 index = 0; fMessage.FindString(name, index, &string) == B_OK;
			index++) {
		if (strcmp(string, value) == 0)
			return index;
	}

	return B_ERROR;
}


status_t
Settings::_GetPath(BPath& path)
{
	status_t status = find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	if (status != B_OK)
		return status;

	path.Append("networktime settings");

	return B_OK;
}


//	#pragma mark - NetworkTimeUpdate


/*!	One synchronization. The view and the update thread both hold a reference,
	so that the thread can finish by itself after it was cancelled.
*/
class NetworkTimeUpdate : public BReferenceable {
public:
	NetworkTimeUpdate(const Settings& settings, const BMessenger& messenger)
		:
		fMessenger(messenger),
		fCancelled(0)
	{
		settings.GetServersToTry(fServers);
	}

	thread_id Start();
	void Cancel() { atomic_set(&fCancelled, 1); }

private:
	static status_t _ThreadEntry(void* data);

	BStringList		fServers;
	BMessenger		fMessenger;
	int32			fCancelled;
};


//	#pragma mark - NetworkTimeView


NetworkTimeView::NetworkTimeView(const char* name)
	:
	BGroupView(name, B_VERTICAL, B_USE_DEFAULT_SPACING),
	fSettings(),
	fServerTextControl(NULL),
	fAddButton(NULL),
	fRemoveButton(NULL),
	fResetButton(NULL),
	fServerListView(NULL),
	fTryAllServersCheckBox(NULL),
	fSynchronizeAtBootCheckBox(NULL),
	fSynchronizeButton(NULL),
	fTextColor(ui_color(B_CONTROL_TEXT_COLOR)),
	fInvalidColor(ui_color(B_FAILURE_COLOR)),
	fUpdateThread(-1)
{
	fSettings.Load();
	_InitView();
}


NetworkTimeView::~NetworkTimeView()
{
	delete fServerTextControl;
	delete fAddButton;
	delete fRemoveButton;
	delete fResetButton;
	delete fServerListView;
	delete fTryAllServersCheckBox;
	delete fSynchronizeAtBootCheckBox;
	delete fSynchronizeButton;
}


void
NetworkTimeView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgSetDefaultServer:
		{
			int32 currentSelection = fServerListView->CurrentSelection();
			if (currentSelection < 0)
				fServerListView->Select(fSettings.GetDefaultServer());
			else {
				fSettings.SetDefaultServer(currentSelection);
				Looper()->PostMessage(new BMessage(kMsgChange));
			}
			break;
		}

		case kMsgServerEdited:
		{
			bool isValid = _IsValidServerName(fServerTextControl->Text());
			fServerTextControl->TextView()->SetFontAndColor(0,
				fServerTextControl->TextView()->TextLength(), NULL, 0,
				isValid ? &fTextColor : &fInvalidColor);
			fAddButton->SetEnabled(isValid);
			break;
		}

		case kMsgAddServer:
			if (!_IsValidServerName(fServerTextControl->Text()))
				break;

			fSettings.AddServer(fServerTextControl->Text());
			_UpdateServerList();
			fServerTextControl->SetText("");
			Looper()->PostMessage(new BMessage(kMsgChange));
			break;

		case kMsgRemoveServer:
		{
			int32 currentSelection = fServerListView->CurrentSelection();
			if (currentSelection < 0)
				break;

			fSettings.RemoveServer(((BStringItem*)
				fServerListView->ItemAt(currentSelection))->Text());
			_UpdateServerList();
			Looper()->PostMessage(new BMessage(kMsgChange));
			break;
		}

		case kMsgResetServerList:
			fSettings.ResetServersToDefaults();
			_UpdateServerList();
			Looper()->PostMessage(new BMessage(kMsgChange));
			break;

		case kMsgTryAllServers:
			fSettings.SetTryAllServers(
				fTryAllServersCheckBox->Value());
			Looper()->PostMessage(new BMessage(kMsgChange));
			break;

		case kMsgSynchronizeAtBoot:
			fSettings.SetSynchronizeAtBoot(fSynchronizeAtBootCheckBox->Value());
			Looper()->PostMessage(new BMessage(kMsgChange));
			break;

		case kMsgStopSynchronization:
			if (fUpdate.IsSet())
				fUpdate->Cancel();

			_DoneSynchronizing();
			break;

		case kMsgSynchronize:
		{
			if (fUpdateThread >= B_OK)
				break;

			fUpdate.SetTo(new NetworkTimeUpdate(fSettings, BMessenger(this)),
				true);
			fUpdateThread = fUpdate->Start();
			if (fUpdateThread < B_OK) {
				fUpdate.Unset();
				break;
			}

			fSynchronizeButton->SetLabel(B_TRANSLATE("Stop"));
			fSynchronizeButton->Message()->what = kMsgStopSynchronization;
			break;
		}

		case kMsgSynchronizationResult:
		{
			// Ignore the result of a synchronization that was stopped.
			if (message->GetInt32("thread", -1) != fUpdateThread)
				break;

			_DoneSynchronizing();

			status_t status;
			if (message->FindInt32("status", (int32 *)&status) == B_OK) {
				if (status == B_OK)
					return;

				const char* errorString;
				message->FindString("error string", &errorString);
				char buffer[256];

				int32 errorCode;
				if (message->FindInt32("error code", &errorCode) == B_OK) {
					snprintf(buffer, sizeof(buffer),
						B_TRANSLATE("The following error occured "
							"while synchronizing:\n%s: %s"),
						errorString, strerror(errorCode));
				} else {
					snprintf(buffer, sizeof(buffer),
						B_TRANSLATE("The following error occured "
							"while synchronizing:\n%s"),
						errorString);
				}

				BAlert* alert = new BAlert(B_TRANSLATE("Time"), buffer,
					B_TRANSLATE("OK"));
				alert->SetFlags(alert->Flags() | B_CLOSE_ON_ESCAPE);
				alert->Go();
			}
			break;
		}

		case kMsgRevert:
			fSettings.Revert();
			fTryAllServersCheckBox->SetValue(fSettings.GetTryAllServers());
			fSynchronizeAtBootCheckBox->SetValue(
				fSettings.GetSynchronizeAtBoot());
			_UpdateServerList();
			break;

		default:
			BGroupView::MessageReceived(message);
			break;
	}
}


void
NetworkTimeView::AttachedToWindow()
{
	fServerTextControl->SetTarget(this);
	fServerListView->SetTarget(this);
	fAddButton->SetTarget(this);
	fAddButton->SetEnabled(false);
	fRemoveButton->SetTarget(this);
	fResetButton->SetTarget(this);
	fTryAllServersCheckBox->SetTarget(this);
	fSynchronizeAtBootCheckBox->SetTarget(this);
	fSynchronizeButton->SetTarget(this);
}


bool
NetworkTimeView::CheckCanRevert()
{
	return fSettings.SettingsChanged();
}


void
NetworkTimeView::_InitView()
{
	fServerTextControl = new BTextControl(NULL, NULL,
		new BMessage(kMsgAddServer));
	fServerTextControl->SetModificationMessage(new BMessage(kMsgServerEdited));

	const float kButtonWidth = fServerTextControl->Frame().Height();

	fAddButton = new BButton("add", "+", new BMessage(kMsgAddServer));
	fAddButton->SetToolTip(B_TRANSLATE("Add"));
	fAddButton->SetExplicitSize(BSize(kButtonWidth, kButtonWidth));

	fRemoveButton = new BButton("remove", "−", new BMessage(kMsgRemoveServer));
	fRemoveButton->SetToolTip(B_TRANSLATE("Remove"));
	fRemoveButton->SetExplicitSize(BSize(kButtonWidth, kButtonWidth));

	fServerListView = new BListView("serverList");
	fServerListView->SetExplicitMinSize(BSize(B_SIZE_UNSET, kButtonWidth * 4));
	fServerListView->SetSelectionMessage(new BMessage(kMsgSetDefaultServer));
	BScrollView* scrollView = new BScrollView("serverScrollView",
		fServerListView, B_FRAME_EVENTS | B_WILL_DRAW, false, true);
	_UpdateServerList();

	fTryAllServersCheckBox = new BCheckBox("tryAllServers",
		B_TRANSLATE("Try all servers"), new BMessage(kMsgTryAllServers));
	fTryAllServersCheckBox->SetValue(fSettings.GetTryAllServers());

	fSynchronizeAtBootCheckBox = new BCheckBox("autoUpdate",
		B_TRANSLATE("Synchronize at boot"),
		new BMessage(kMsgSynchronizeAtBoot));
	fSynchronizeAtBootCheckBox->SetValue(fSettings.GetSynchronizeAtBoot());

	fResetButton = new BButton("reset",
		B_TRANSLATE("Reset to default server list"),
		new BMessage(kMsgResetServerList));

	fSynchronizeButton = new BButton("update", B_TRANSLATE("Synchronize"),
		new BMessage(kMsgSynchronize));

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.AddGroup(B_VERTICAL, B_USE_SMALL_SPACING)
			.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
				.Add(fServerTextControl)
				.Add(fAddButton)
			.End()
			.AddGroup(B_HORIZONTAL, B_USE_SMALL_SPACING)
				.Add(scrollView)
				.AddGroup(B_VERTICAL, B_USE_SMALL_SPACING)
					.Add(fRemoveButton)
					.AddGlue()
				.End()
			.End()
		.End()
		.AddGroup(B_HORIZONTAL)
			.AddGroup(B_VERTICAL, 0)
				.Add(fTryAllServersCheckBox)
				.Add(fSynchronizeAtBootCheckBox)
			.End()
		.End()
		.AddGroup(B_HORIZONTAL)
			.Add(fResetButton)
			.AddGlue()
			.Add(fSynchronizeButton)
		.End()
		.SetInsets(B_USE_WINDOW_SPACING, B_USE_WINDOW_SPACING,
			B_USE_WINDOW_SPACING, B_USE_DEFAULT_SPACING);
}


void
NetworkTimeView::_UpdateServerList()
{
	BListItem* item;
	while ((item = fServerListView->RemoveItem((int32)0)) != NULL)
		delete item;

	const char* server;
	int32 index = 0;
	while ((server = fSettings.GetServer(index++)) != NULL)
		fServerListView->AddItem(new BStringItem(server));

	fServerListView->Select(fSettings.GetDefaultServer());
	fServerListView->ScrollToSelection();

	fRemoveButton->SetEnabled(fServerListView->CountItems() > 0);
}


void
NetworkTimeView::_DoneSynchronizing()
{
	fUpdate.Unset();
	fUpdateThread = -1;
	fSynchronizeButton->SetLabel(B_TRANSLATE("Synchronize again"));
	fSynchronizeButton->Message()->what = kMsgSynchronize;
}


bool
NetworkTimeView::_IsValidServerName(const char* serverName)
{
	if (serverName == NULL || *serverName == '\0')
		return false;

	for (int32 i = 0; serverName[i] != '\0'; i++) {
		char c = serverName[i];
		// Simple URL validation, no scheme should be present
		if (!(isalnum(c) || c == '.' || c == '-' || c == '_'))
			return false;
	}

	return true;
}


//	#pragma mark - update functions


static status_t
update_time(const BStringList& servers, const char** errorString,
	int32* errorCode, int32* cancelled)
{
	*errorString = B_TRANSLATE("No time server is selected");
	status_t status = B_ENTRY_NOT_FOUND;

	for (int32 index = 0; index < servers.CountStrings(); index++) {
		status = ntp_update_time(servers.StringAt(index).String(), errorString,
			errorCode, cancelled);
		if (status == B_OK || status == B_CANCELED)
			break;
	}

	return status;
}


status_t
update_time(const Settings& settings, const char** errorString,
	int32* errorCode)
{
	BStringList servers;
	settings.GetServersToTry(servers);
	return update_time(servers, errorString, errorCode, NULL);
}


thread_id
NetworkTimeUpdate::Start()
{
	thread_id thread = spawn_thread(_ThreadEntry, "ntpUpdate", 64, this);
	if (thread < B_OK)
		return thread;

	AcquireReference();
		// released by the thread
	resume_thread(thread);
	return thread;
}


status_t
NetworkTimeUpdate::_ThreadEntry(void* data)
{
	BReference<NetworkTimeUpdate> update((NetworkTimeUpdate*)data, true);

	const char* errorString = NULL;
	int32 errorCode = 0;
	status_t status = update_time(update->fServers, &errorString, &errorCode,
		&update->fCancelled);
	if (status == B_CANCELED)
		return B_OK;

	BMessage result(kMsgSynchronizationResult);
	result.AddInt32("thread", find_thread(NULL));
	result.AddInt32("status", status);
	result.AddString("error string", errorString);
	if (errorCode != 0)
		result.AddInt32("error code", errorCode);

	update->fMessenger.SendMessage(&result);
	return B_OK;
}
