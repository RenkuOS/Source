/*
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include "PairingConfirmationWindow.h"

#include <Application.h>
#include <Button.h>
#include <Catalog.h>
#include <LayoutBuilder.h>
#include <MessageRunner.h>
#include <String.h>
#include <StringView.h>

#include <bluetooth/bdaddrUtils.h>

#include <BluetoothIconView.h>

#include "Debug.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Pairing confirmation"


static const uint32 kMsgAccept = 'pcAc';
static const uint32 kMsgReject = 'pcRj';
static const uint32 kMsgTimeout = 'pcTo';

// the device gives up on the pairing after about as long
static const bigtime_t kAnswerTimeout = 30000000;


PairingConfirmationWindow::PairingConfirmationWindow(hci_id hid,
	bdaddr_t address, uint32 passkey, const char* name, bool showCode,
	const char* question, int32 requestID)
	:
	BWindow(BRect(700, 200, 1000, 400), B_TRANSLATE("Bluetooth pairing"),
		B_FLOATING_WINDOW_LOOK, B_NORMAL_WINDOW_FEEL,
		B_NOT_ZOOMABLE | B_NOT_RESIZABLE | B_AUTO_UPDATE_SIZE_LIMITS),
	fHid(hid),
	fAddress(address),
	fRequestID(requestID),
	fAnswered(false),
	fTimeout(NULL)
{
	BString code;
	code.SetToFormat("%06" B_PRIu32, passkey % 1000000);
	BStringView* codeView = new BStringView("code", code.String());
	BFont font(be_bold_font);
	font.SetSize(font.Size() * 2);
	codeView->SetFont(&font);

	BString device;
	if (name != NULL && name[0] != '\0') {
		device.SetToFormat("%s (%s)", name,
			bdaddrUtils::ToString(address).String());
	} else
		device = bdaddrUtils::ToString(address);

	BString message;
	if (question != NULL)
		message = question;
	else if (showCode)
		message = B_TRANSLATE("Pair with this device if it shows the same "
			"code:");
	else
		message.SetToFormat(B_TRANSLATE("Pair with %s?"), device.String());
	BStringView* deviceView = new BStringView("device", device.String());

	BButton* acceptButton = new BButton("accept", B_TRANSLATE("Pair"),
		new BMessage(kMsgAccept));

	BLayoutBuilder::Group<>(this, B_HORIZONTAL)
		.SetInsets(B_USE_WINDOW_SPACING)
		.Add(new Bluetooth::BluetoothIconView())
		.AddGroup(B_VERTICAL)
			.Add(new BStringView("message", message.String()))
			.Add(deviceView)
			.Add(codeView)
			.AddGroup(B_HORIZONTAL)
				.AddGlue()
				.Add(new BButton("reject", B_TRANSLATE("Reject"),
					new BMessage(kMsgReject)))
				.Add(acceptButton)
			.End()
		.End();
	acceptButton->MakeDefault(true);
	if (!showCode) {
		// Just Works: there is no code, the device is in the question
		deviceView->Hide();
		codeView->Hide();
	}

	BMessage timeout(kMsgTimeout);
	fTimeout = new BMessageRunner(BMessenger(this), &timeout, kAnswerTimeout,
		1);

	CenterOnScreen();
}


PairingConfirmationWindow::~PairingConfirmationWindow()
{
	delete fTimeout;
}


void
PairingConfirmationWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgAccept:
			_Answer(true);
			Quit();
			break;

		case kMsgReject:
		case kMsgTimeout:
			_Answer(false);
			Quit();
			break;

		default:
			BWindow::MessageReceived(message);
			break;
	}
}


bool
PairingConfirmationWindow::QuitRequested()
{
	// closed without an answer
	_Answer(false);
	return true;
}


void
PairingConfirmationWindow::_Answer(bool accept)
{
	if (fAnswered)
		return;
	fAnswered = true;

	TRACE_BT("PairingConfirmationWindow: %s %s\n",
		accept ? "accepted" : "rejected",
		bdaddrUtils::ToString(fAddress).String());

	BMessage reply(kMsgUserConfirmationReply);
	reply.AddInt32("hci_id", fHid);
	reply.AddData("bdaddr", B_ANY_TYPE, &fAddress, sizeof(bdaddr_t));
	reply.AddBool("accept", accept);
	if (fRequestID >= 0)
		reply.AddInt32("request_id", fRequestID);
	be_app->PostMessage(&reply);
}
