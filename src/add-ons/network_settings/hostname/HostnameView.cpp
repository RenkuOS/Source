/*
 * Copyright 2019 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *      Adrien Destugues, pulkomandy@pulkomandy.tk
 *		Rob Gill, <rrobgill@protonmail.com>
 */


#include "HostnameView.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>

#include <Alert.h>
#include <Button.h>
#include <Catalog.h>
#include <LayoutBuilder.h>
#include <StringView.h>
#include <TextControl.h>


static const int32 kMsgApply = 'aply';

// The limits of RFC 1035 for a name in its textual form
static const int kMaxHostnameLength = 253;
static const int kMaxLabelLength = 63;


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "HostnameView"


HostnameView::HostnameView(BNetworkSettingsItem* item)
	:
	BView("hostname", 0),
	fItem(item)
{
	BStringView* titleView = new BStringView("title",
		B_TRANSLATE("Hostname settings"));
	titleView->SetFont(be_bold_font);
	titleView->SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, B_SIZE_UNSET));

	fHostname = new BTextControl(B_TRANSLATE("Hostname:"), "", NULL);
	fApplyButton = new BButton(B_TRANSLATE("Apply"), new BMessage(kMsgApply));

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.Add(titleView)
		.Add(fHostname)
		.AddGlue()
		.AddGroup(B_HORIZONTAL)
			.AddGlue()
			.Add(fApplyButton);

	_LoadHostname();
	fOriginalHostname = fSavedHostname;
}


HostnameView::~HostnameView()
{
}


status_t
HostnameView::Revert()
{
	status_t status = B_OK;
	if (IsRevertable()) {
		status = _SaveHostname(fOriginalHostname);
		if (status == B_OK)
			fItem->NotifySettingsUpdated();
	}

	// Give up what has been entered, but not saved
	fHostname->SetText(fSavedHostname);
	fHostname->MarkAsInvalid(false);
	return status;
}


bool
HostnameView::IsRevertable() const
{
	// If there was no hostname, there is nothing to go back to
	return !fOriginalHostname.IsEmpty() && fSavedHostname != fOriginalHostname;
}


void
HostnameView::AttachedToWindow()
{
	fApplyButton->SetTarget(this);
}


void
HostnameView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgApply:
			_Apply();
			break;

		default:
			BView::MessageReceived(message);
			break;
	}
}


status_t
HostnameView::_LoadHostname()
{
	char hostname[MAXHOSTNAMELEN];
	if (gethostname(hostname, sizeof(hostname)) != 0)
		return errno;

	fSavedHostname = hostname;
	fHostname->SetText(fSavedHostname);
	return B_OK;
}


status_t
HostnameView::_SaveHostname(const BString& hostname)
{
	if (sethostname(hostname.String(), hostname.Length()) != 0) {
		status_t status = errno;

		BString text;
		text.SetToFormat(B_TRANSLATE("Could not save the hostname: %s"),
			strerror(status));
		BAlert* alert = new BAlert(B_TRANSLATE("Hostname error"),
			text.String(), B_TRANSLATE("OK"));
		alert->Go(NULL);
		return status;
	}

	fSavedHostname = hostname;
	return B_OK;
}


void
HostnameView::_Apply()
{
	BString hostname(fHostname->Text());
	hostname.Trim();

	bool valid = _IsValidHostname(hostname);
	fHostname->MarkAsInvalid(!valid);
	if (!valid) {
		BString text;
		text.SetToFormat(B_TRANSLATE("A hostname can have up to %d "
			"characters, and can only contain the letters A to Z, digits, and "
			"hyphens. Dots can separate several parts of up to %d characters "
			"each, and no part can start or end with a hyphen."),
			kMaxHostnameLength, kMaxLabelLength);
		BAlert* alert = new BAlert(B_TRANSLATE("Invalid hostname"),
			text.String(), B_TRANSLATE("OK"));
		alert->Go(NULL);
		return;
	}

	if (_SaveHostname(hostname) != B_OK)
		return;

	fHostname->SetText(hostname);
	fItem->NotifySettingsUpdated();
}


/*!	Checks the name against the rules of RFC 952, and RFC 1123 section 2.1. */
/*static*/ bool
HostnameView::_IsValidHostname(const BString& hostname)
{
	if (hostname.IsEmpty() || hostname.Length() > kMaxHostnameLength)
		return false;

	int32 labelLength = 0;
	for (int32 i = 0; i <= hostname.Length(); i++) {
		// The terminating null byte ends the last label
		char c = hostname.String()[i];
		if (c == '.' || c == '\0') {
			if (labelLength == 0 || labelLength > kMaxLabelLength
				|| hostname[i - 1] == '-')
				return false;
			labelLength = 0;
			continue;
		}

		bool alphanumeric = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
			|| (c >= '0' && c <= '9');
		if (!alphanumeric && (c != '-' || labelLength == 0))
			return false;
		labelLength++;
	}

	return true;
}
