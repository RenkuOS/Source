/*
 * Copyright 2026, RenkuOS project. All rights reserved.
 * SPDX-License-Identifier: MIT
 * Distributed under the terms of the MIT license.
 */

#include "ShareDialog.h"

#include <Alert.h>
#include <Box.h>
#include <Button.h>
#include <CheckBox.h>
#include <GroupLayout.h>
#include <GroupLayoutBuilder.h>
#include <LayoutBuilder.h>
#include <SpaceLayoutItem.h>
#include <StringView.h>
#include <TextControl.h>

#include <FindDirectory.h>
#include <Path.h>
#include <ShareRegistry.h>

#include <string.h>


enum {
	MSG_APPLY = 'aply',
	MSG_SHARED_TOGGLED = 'shtg',
};


ShareDialog::ShareDialog(const char* folderPath, const char* folderName)
	:
	BWindow(BRect(0, 0, 420, 100), "Share folder", B_TITLED_WINDOW,
		B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS),
	fFolderPath(folderPath)
{
	BStringView* header = new BStringView("header", "");
	BString headerText;
	headerText << "Configure network sharing for '" << folderName << "'";
	header->SetText(headerText.String());

	fSharedBox = new BCheckBox("shared", "Share this folder on the network",
		new BMessage(MSG_SHARED_TOGGLED));

	fNameControl = new BTextControl("name", "Share name:", folderName, NULL);
	fCommentControl = new BTextControl("comment", "Comment:", "", NULL);
	fWriteBox = new BCheckBox("write",
		"Allow others to create and change files", NULL);
	fGuestBox = new BCheckBox("guest",
		"Allow access without a user account (guest access)", NULL);
	fGuestBox->SetValue(B_CONTROL_ON);
		// every session is a guest session until real authentication
		// lands; defaulting off would produce shares nobody can reach

	BButton* applyButton = new BButton("apply", "Apply",
		new BMessage(MSG_APPLY));
	BButton* closeButton = new BButton("close", "Close",
		new BMessage(B_QUIT_REQUESTED));

	BGroupLayout* layout = new BGroupLayout(B_VERTICAL, B_USE_DEFAULT_SPACING);
	SetLayout(layout);
	BGroupLayoutBuilder(layout)
		.Add(header)
		.Add(fSharedBox)
		.Add(fNameControl)
		.Add(fCommentControl)
		.Add(fWriteBox)
		.Add(fGuestBox)
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(closeButton)
			.Add(applyButton)
		.End()
		.SetInsets(B_USE_WINDOW_SPACING, B_USE_WINDOW_SPACING,
			B_USE_WINDOW_SPACING, B_USE_WINDOW_SPACING);

	_LoadState();

	// fields only matter while the share is enabled
	bool enabled = fSharedBox->Value() == B_CONTROL_ON;
	fNameControl->SetEnabled(enabled);
	fCommentControl->SetEnabled(enabled);
	fWriteBox->SetEnabled(enabled);
	fGuestBox->SetEnabled(enabled);

	CenterOnScreen();
}


ShareDialog::~ShareDialog()
{
}


void
ShareDialog::_LoadState()
{
	BPrivate::BShareRegistry registry;
	if (registry.InitCheck() != B_OK)
		return;

	BPrivate::BShareInfo existing;
	// shares are keyed by name, not path; find whether this folder is
	// already shared under any name
	std::vector<BPrivate::BShareInfo> shares;
	if (registry.ListShares(shares) != B_OK)
		return;
	for (size_t i = 0; i < shares.size(); i++) {
		if (shares[i].path == fFolderPath) {
			fSharedBox->SetValue(B_CONTROL_ON);
			fNameControl->SetText(shares[i].name.String());
			fCommentControl->SetText(shares[i].comment.String());
			fWriteBox->SetValue(shares[i].writeAccess
				? B_CONTROL_ON : B_CONTROL_OFF);
			fGuestBox->SetValue(shares[i].guestAccess
				? B_CONTROL_ON : B_CONTROL_OFF);
			return;
		}
	}
}


status_t
ShareDialog::_Apply(BString& errorMessage)
{
	BPrivate::BShareRegistry registry;
	if (registry.InitCheck() != B_OK) {
		errorMessage = "The share registry is not available.";
		return B_ERROR;
	}

	// unsharing means removing every share pointing at this folder --
	// normally exactly one
	std::vector<BPrivate::BShareInfo> shares;
	status_t listed = registry.ListShares(shares);
	if (listed != B_OK) {
		// acting on an empty or partial list is how shares get lost:
		// unsharing would remove nothing and report success with the
		// folder still shared
		errorMessage.SetToFormat("The existing shares could not be"
			" listed: %s", strerror(listed));
		return listed;
	}

	if (fSharedBox->Value() != B_CONTROL_ON) {
		for (size_t i = 0; i < shares.size(); i++) {
			if (shares[i].path != fFolderPath)
				continue;
			status_t removed = registry.RemoveShare(shares[i].name.String());
			if (removed != B_OK) {
				errorMessage.SetToFormat("The share \"%s\" could not be"
					" removed: %s", shares[i].name.String(),
					strerror(removed));
				return removed;
			}
		}
		return B_OK;
	}

	BPrivate::BShareInfo info;
	info.name = fNameControl->Text();
	info.path = fFolderPath;
	info.comment = fCommentControl->Text();
	info.writeAccess = fWriteBox->Value() == B_CONTROL_ON;
	info.guestAccess = fGuestBox->Value() == B_CONTROL_ON;

	if (!BPrivate::BShareRegistry::IsValidShareName(info.name.String(),
			&errorMessage)) {
		return B_BAD_VALUE;
	}

	// the name is the share's identity on the network: another folder
	// exported under the same name must never be silently replaced,
	// or its clients would suddenly see this folder instead
	for (size_t i = 0; i < shares.size(); i++) {
		if (shares[i].name.ICompare(info.name) == 0
			&& shares[i].path != fFolderPath) {
			errorMessage.SetToFormat(
				"The name \"%s\" already belongs to the shared folder"
				" \"%s\". Choose a different name, or unshare that"
				" folder first.", info.name.String(), shares[i].path.String());
			return B_BAD_VALUE;
		}
	}

	// write before removing: if the write fails, the old definition
	// must still be there -- removing first could lose both
	status_t status = registry.WriteShare(info);
	if (status != B_OK) {
		errorMessage.SetToFormat("The share could not be written: %s",
			strerror(status));
		return status;
	}

	// a rename means the old definition points at this folder under a
	// different name; clear it now that the new one exists. failure
	// here still matters: the folder would otherwise be shared twice
	for (size_t i = 0; i < shares.size(); i++) {
		// case matters here: share files are keyed case-insensitively,
		// so a rename that only changes case ("Music" to "music") has
		// already overwritten the old file with the new definition --
		// removing the old name would unlink the share that was just
		// written, and the folder would silently end up unshared
		if (shares[i].path == fFolderPath && shares[i].name != info.name
			&& shares[i].name.ICompare(info.name) != 0) {
			status_t removed = registry.RemoveShare(shares[i].name.String());
			if (removed != B_OK) {
				errorMessage.SetToFormat("The share was written, but the"
					" old name \"%s\" could not be removed: %s",
					shares[i].name.String(), strerror(removed));
				return removed;
			}
		}
	}
	return B_OK;
}


void
ShareDialog::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case MSG_SHARED_TOGGLED:
		{
			bool enabled = fSharedBox->Value() == B_CONTROL_ON;
			fNameControl->SetEnabled(enabled);
			fCommentControl->SetEnabled(enabled);
			fWriteBox->SetEnabled(enabled);
			fGuestBox->SetEnabled(enabled);
			break;
		}
		case MSG_APPLY:
		{
			// the home folder with write access hands every document
			// the user owns to the network; sharing Music or Photos
			// write-enabled is fine, but the whole home folder is the
			// mistake people actually regret -- make it a conscious
			// choice instead of a checkbox click
			if (fSharedBox->Value() == B_CONTROL_ON
				&& fWriteBox->Value() == B_CONTROL_ON) {
				BPath home;
				// an exact match is not enough: sharing /boot or /
				// write-enabled exposes home just as completely, so
				// warn whenever home is the shared folder or anywhere
				// underneath it
				bool coversHome = false;
				if (find_directory(B_USER_DIRECTORY, &home) == B_OK) {
					const char* homePath = home.Path();
					size_t folderLength = strlen(fFolderPath);
					// ignore trailing slashes: "/boot/" covers home
					// exactly as much as "/boot" does
					while (folderLength > 1
						&& fFolderPath[folderLength - 1] == '/')
						folderLength--;
					coversHome = strcmp(fFolderPath, "/") == 0
						|| (strncmp(homePath, fFolderPath, folderLength)
							== 0
							&& (homePath[folderLength] == '\0'
								|| homePath[folderLength] == '/'));
				}
				if (coversHome) {
					BAlert* warning = new BAlert("Share folder",
						"This is your home folder. Everything in it, "
						"including your documents and settings, will "
						"be writable from the network. Are you sure?",
						"Share anyway", "Cancel", NULL,
						B_WIDTH_AS_USUAL, B_WARNING_ALERT);
					// synchronous Go() -- the answer decides whether
					// the apply happens at all
					if (warning->Go() != 0)
						break;
				}
			}
			BString errorMessage;
			status_t status = _Apply(errorMessage);
			if (status == B_OK) {
				// close like the close button does; QuitRequested()
				// itself only answers whether closing is allowed
				PostMessage(B_QUIT_REQUESTED);
			} else {
				if (errorMessage.IsEmpty())
					errorMessage = "The share could not be applied.";
				BAlert* alert = new BAlert("Share folder",
					errorMessage.String(), "OK", NULL, NULL,
					B_WIDTH_AS_USUAL, B_STOP_ALERT);
				alert->Go(NULL);
				// the window stays open so nothing is lost silently
			}
			break;
		}
		default:
			BWindow::MessageReceived(message);
	}
}
