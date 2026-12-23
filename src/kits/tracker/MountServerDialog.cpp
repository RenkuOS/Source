/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "MountServerDialog.h"

#include <Alert.h>
#include <Application.h>
#include <Button.h>
#include <Catalog.h>
#include <Directory.h>
#include <Entry.h>
#include <LayoutBuilder.h>
#include <Locale.h>
#include <Path.h>
#include <TextControl.h>

#include <fs_volume.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "Commands.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "MountServerDialog"


static const uint32 kMsgMountServerNow = 'msmn';
static const uint32 kMsgUpdateMountPoint = 'msup';
static const uint32 kMsgMountPointEdited = 'mped';


namespace BPrivate {

MountServerDialog::MountServerDialog()
	:
	BWindow(BRect(0, 0, 380, 0), B_TRANSLATE("Connect to server"),
		B_TITLED_WINDOW, B_NOT_ZOOMABLE | B_NOT_RESIZABLE
			| B_AUTO_UPDATE_SIZE_LIMITS | B_CLOSE_ON_ESCAPE),
	fMountPointAuto(true),
	fSettingMountPoint(false)
{
	fServer = new BTextControl(B_TRANSLATE("Server:"), NULL,
		new BMessage(kMsgUpdateMountPoint));
	fServer->SetModificationMessage(new BMessage(kMsgUpdateMountPoint));

	fShare = new BTextControl(B_TRANSLATE("Share:"), NULL,
		new BMessage(kMsgUpdateMountPoint));
	fShare->SetModificationMessage(new BMessage(kMsgUpdateMountPoint));

	fUser = new BTextControl(B_TRANSLATE("User:"), NULL, NULL);
	fPassword = new BTextControl(B_TRANSLATE("Password:"), NULL, NULL);
	fPassword->TextView()->HideTyping(true);

	fMountPoint = new BTextControl(B_TRANSLATE("Mount point:"), NULL, NULL);
	fMountPoint->SetModificationMessage(new BMessage(kMsgMountPointEdited));

	BButton* mountButton = new BButton(B_TRANSLATE("Mount"),
		new BMessage(kMsgMountServerNow));
	mountButton->MakeDefault(true);
	BButton* cancelButton = new BButton(B_TRANSLATE("Cancel"),
		new BMessage(B_QUIT_REQUESTED));

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.SetInsets(B_USE_WINDOW_INSETS)
		.AddGrid(B_USE_SMALL_SPACING, B_USE_SMALL_SPACING)
			.Add(fServer->CreateLabelLayoutItem(), 0, 0)
			.Add(fServer->CreateTextViewLayoutItem(), 1, 0)
			.Add(fShare->CreateLabelLayoutItem(), 0, 1)
			.Add(fShare->CreateTextViewLayoutItem(), 1, 1)
			.Add(fUser->CreateLabelLayoutItem(), 0, 2)
			.Add(fUser->CreateTextViewLayoutItem(), 1, 2)
			.Add(fPassword->CreateLabelLayoutItem(), 0, 3)
			.Add(fPassword->CreateTextViewLayoutItem(), 1, 3)
			.Add(fMountPoint->CreateLabelLayoutItem(), 0, 4)
			.Add(fMountPoint->CreateTextViewLayoutItem(), 1, 4)
		.End()
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(cancelButton)
			.Add(mountButton)
		.End()
	.End();

	fServer->MakeFocus(true);
	CenterOnScreen();
}


void
MountServerDialog::_UpdateMountPoint()
{
	// auto-fill tracks the share name only until the user types into
	// the mount point field themselves; once they do, their value wins
	if (!fMountPointAuto)
		return;

	BString share = fShare->Text();
	if (share.Length() == 0) {
		fSettingMountPoint = true;
		fMountPoint->SetText("");
		fSettingMountPoint = false;
		return;
	}

	// strip leading slashes/backslashes from the share name to
	// derive the default mount point
	const char* name = share.String();
	while (*name == '/' || *name == '\\')
		name++;

	BString path;
	path.SetToFormat("/boot/home/%s", name);
	fSettingMountPoint = true;
	fMountPoint->SetText(path.String());
	fSettingMountPoint = false;
}


void
MountServerDialog::_Mount()
{
	const char* server = fServer->Text();
	const char* share = fShare->Text();
	const char* mountPoint = fMountPoint->Text();

	if (server[0] == '\0' || share[0] == '\0' || mountPoint[0] == '\0') {
		BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
			B_TRANSLATE("Server, share and mount point must all be filled in."),
			B_TRANSLATE("OK"), NULL, NULL, B_WIDTH_AS_USUAL, B_WARNING_ALERT);
		alert->Go();
		return;
	}

	// create the mount point directory if it does not exist
	struct stat statBuffer;
	if (stat(mountPoint, &statBuffer) != 0) {
		if (mkdir(mountPoint, 0755) != 0) {
			BString message;
			message.SetToFormat(B_TRANSLATE(
				"Could not create mount point '%s': %s"),
				mountPoint, strerror(errno));
			BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
				message.String(), B_TRANSLATE("OK"), NULL, NULL,
				B_WIDTH_AS_USUAL, B_WARNING_ALERT);
			alert->Go();
			return;
		}
	} else if (!S_ISDIR(statBuffer.st_mode)) {
		BString message;
		message.SetToFormat(B_TRANSLATE("'%s' exists and is not a directory."),
			mountPoint);
		BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
			message.String(), B_TRANSLATE("OK"), NULL, NULL, B_WIDTH_AS_USUAL,
			B_WARNING_ALERT);
		alert->Go();
		return;
	}

	BString parameters;
	parameters.SetToFormat("server=%s,share=%s,user=%s,password=%s",
		server, share, fUser->Text(), fPassword->Text());

	dev_t volume = fs_mount_volume(mountPoint, NULL, "smbfs", 0,
		parameters.String());
	if (volume < B_OK) {
		BString message;
		message.SetToFormat(B_TRANSLATE(
			"Could not mount the share: %s"),
			strerror(volume));
		BAlert* alert = new BAlert(B_TRANSLATE("Mount server"),
			message.String(), B_TRANSLATE("OK"), NULL, NULL, B_WIDTH_AS_USUAL,
			B_WARNING_ALERT);
		alert->Go();
		return;
	}

	// tell Tracker to open the new mount, as if the user had opened the
	// mount point folder themselves
	BMessage message(B_REFS_RECEIVED);
	BEntry entry(mountPoint);
	entry_ref ref;
	if (entry.GetRef(&ref) == B_OK)
		message.AddRef("refs", &ref);
	be_app->PostMessage(&message);

	PostMessage(B_QUIT_REQUESTED);
}


void
MountServerDialog::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgMountServerNow:
			_Mount();
			break;

		case kMsgUpdateMountPoint:
			_UpdateMountPoint();
			break;

		case kMsgMountPointEdited:
			if (!fSettingMountPoint)
				fMountPointAuto = false;
			break;

		default:
			BWindow::MessageReceived(message);
	}
}

} // namespace BPrivate
