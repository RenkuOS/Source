/*
 * Copyright 2008-2009, Oliver Ruiz Dorantes, <oliver.ruiz.dorantes@gmail.com>
 * Copyright 2021, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 * 		Fredrik Modéen <fredrik_at_modeen.se>
 */

#include <Alert.h>
#include <Button.h>
#include <Catalog.h>
#include <DurationFormat.h>
#include <LayoutBuilder.h>
#include <ListItem.h>
#include <ListView.h>
#include <MessageRunner.h>
#include <ScrollView.h>
#include <SpaceLayoutItem.h>
#include <StatusBar.h>
#include <StringFormat.h>
#include <TabView.h>
#include <TextView.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/DiscoveryAgent.h>
#include <bluetooth/DiscoveryListener.h>
#include <bluetooth/LocalDevice.h>

#include "defs.h"
#include "DeviceListItem.h"
#include "InquiryPanel.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Inquiry panel"

using Bluetooth::DeviceListItem;

// private funcionaility provided by kit
extern uint8 GetInquiryTime();

static const uint32 kMsgStart = 'InSt';
static const uint32 kMsgFinish = 'InFn';
static const uint32 kMsgCancel = 'InCl';
static const uint32 kMsgShowDebug = 'ShDG';

static const uint32 kMsgInquiry = 'iQbt';
static const uint32 kMsgAddListDevice = 'aDdv';

static const uint32 kMsgSelected = 'isLt';
static const uint32 kMsgSecond = 'sCMs';
static const uint32 kMsgRetrieve = 'IrEt';
static const uint32 kMsgStartTimeout = 'InTo';

// how long the controller has to confirm the start of a scan
static const bigtime_t kStartTimeout = 5000000;


class PanelDiscoveryListener : public DiscoveryListener {

public:

	PanelDiscoveryListener(InquiryPanel* iPanel)
		:
		DiscoveryListener(),
		fInquiryPanel(iPanel)
	{

	}


	void
	DeviceDiscovered(RemoteDevice* btDevice, DeviceClass cod)
	{
		DeviceListItem* item = new DeviceListItem(btDevice);
		item->SetShowAddress(true);
		BMessage* message = new BMessage(kMsgAddListDevice);
		message->AddPointer("remoteItem", item);
		fInquiryPanel->PostMessage(message);
	}


	void
	InquiryResponse(int discType)
	{
		BMessage* message;
		switch (discType) {
			case BT_INQUIRY_COMPLETED:
				message = new BMessage(kMsgFinish);
				fInquiryPanel->PostMessage(message);
				break;

			case BT_INQUIRY_TERMINATED:
				message = new BMessage(kMsgCancel);
				fInquiryPanel->PostMessage(message);
				break;

			case BT_INQUIRY_ERROR:
				break;
		}
	}


	void
	InquiryStarted(status_t status)
	{
		BMessage* message = new BMessage(kMsgStart);
		message->AddInt32("status", status);
		fInquiryPanel->PostMessage(message);
	}

private:
	InquiryPanel*	fInquiryPanel;

};


InquiryPanel::InquiryPanel(BRect frame, LocalDevice* lDevice)
	:
	BWindow(frame, B_TRANSLATE_SYSTEM_NAME("Bluetooth"), B_FLOATING_WINDOW,
	B_NOT_ZOOMABLE | B_AUTO_UPDATE_SIZE_LIMITS,	B_ALL_WORKSPACES ),
	fMessenger(this),
 	fScanning(false),
 	fRetrieving(false),
 	fScanCount(0),
	fLocalDevice(lDevice),
	fDiscoveryAgent(NULL),
	fDiscoveryListener(NULL)
{
	fScanProgress = new BStatusBar("status", B_TRANSLATE("Scanning progress:"), "");
	activeColor = fScanProgress->BarColor();

	if (fLocalDevice == NULL)
		fLocalDevice = LocalDevice::GetLocalDevice();

	fMessage = new BTextView("description", B_WILL_DRAW);
	fMessage->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
	fMessage->SetLowColor(fMessage->ViewColor());
	fMessage->MakeEditable(false);
	fMessage->MakeSelectable(false);

	fScanButton = new BButton("Scan", B_TRANSLATE("Scan"), new BMessage(kMsgInquiry), B_WILL_DRAW);

	fCancelButton = new BButton("cancel", B_TRANSLATE("Cancel"),
		new BMessage(kMsgCancel), B_WILL_DRAW);
	fCancelButton->SetEnabled(false);

	fAddButton = new BButton("add", B_TRANSLATE("Pair"),
		new BMessage(kMsgAddToRemoteList), B_WILL_DRAW);
	fAddButton->SetEnabled(false);

	fRemoteList = new BListView("AttributeList", B_SINGLE_SELECTION_LIST);
	fRemoteList->SetSelectionMessage(new BMessage(kMsgSelected));

	fScrollView = new BScrollView("ScrollView", fRemoteList, 0, false, true);
	fScrollView->SetViewUIColor(B_PANEL_BACKGROUND_COLOR);

	if (fLocalDevice != NULL) {
		fMessage->SetText(B_TRANSLATE(
			"Make sure Bluetooth capabilities of the remote device are activated before "
			"starting the scan."));
		fScanButton->SetEnabled(true);
		fDiscoveryAgent = fLocalDevice->GetDiscoveryAgent();
		fDiscoveryListener = new PanelDiscoveryListener(this);

		SetTitle((const char*)(fLocalDevice->GetFriendlyName().String()));
	} else {
		fMessage->SetText(B_TRANSLATE("This computer doesn't seem to have Bluetooth support."));
		fScanButton->SetEnabled(false);
	}

	fRetrieveMessage = new BMessage(kMsgRetrieve);
	fSecondsMessage = new BMessage(kMsgSecond);

	BLayoutBuilder::Group<>(this, B_VERTICAL, B_USE_SMALL_SPACING)
		.SetInsets(B_USE_SMALL_SPACING)
		.Add(fMessage, 0)
		.Add(fScanProgress, 10)
		.Add(fScrollView, 20)
		.AddGroup(B_HORIZONTAL, 10)
			.Add(fAddButton)
			.AddGlue()
			.Add(fCancelButton)
			.Add(fScanButton)
		.End()
	.End();

	// the panel is opened to look for devices: start right away
	if (fLocalDevice != NULL)
		PostMessage(kMsgInquiry);
}


void
InquiryPanel::MessageReceived(BMessage* message)
{
	static float timer = 0; // expected time of the inquiry process
	static float scanningTime = 0;
	static int32 retrievalIndex = 0;
	static bool labelPlaced = false;

	switch (message->what) {
		case kMsgInquiry:
			// one at a time: a second inquiry, asked for before the first one
			// was confirmed (a double click), was refused by the controller
			// and its refusal started the countdown again
			if (fScanning || !fScanButton->IsEnabled())
				break;
			fScanButton->SetEnabled(false);

			// emptied before the inquiry, not when it is confirmed: the first
			// devices found may come before the confirmation, and were then
			// taken away again a moment after they were shown
			_EmptyList();

			fScanCount++;
			if (fDiscoveryAgent->StartInquiry(BT_GIAC, fDiscoveryListener,
					GetInquiryTime()) != B_OK) {
				fScanProgress->SetTrailingText(
					B_TRANSLATE("The scan could not start"));
				fScanButton->SetEnabled(true);
				break;
			}

			{
				// without a confirmation, the button would stay disabled
				BMessage timeout(kMsgStartTimeout);
				timeout.AddInt32("scan", fScanCount);
				BMessageRunner::StartSending(fMessenger, &timeout,
					kStartTimeout, 1);
			}

			timer = BT_BASE_INQUIRY_TIME * GetInquiryTime() + 1;
			// does it works as expected?
			fScanProgress->SetMaxValue(timer);

		break;

		case kMsgStartTimeout:
			if (message->GetInt32("scan", -1) == fScanCount && !fScanning
				&& !fRetrieving && !fScanButton->IsEnabled()) {
				// it may run all the same, with its confirmation lost
				fDiscoveryAgent->CancelInquiry(fDiscoveryListener);
				fScanProgress->SetTrailingText(
					B_TRANSLATE("The scan could not start"));
				fScanButton->SetEnabled(true);
			}
		break;

		case kMsgAddListDevice:
		{
			DeviceListItem* listItem;

			message->FindPointer("remoteItem", (void **)&listItem);

			fRemoteList->AddItem(listItem);
			listItem->RequestKind(this);
		}
		break;

		case BT_MSG_GET_DEVICE_INFO:
		{
			// the services of a device, asked for by DeviceListItem
			const char* address;
			if (message->FindString("address", &address) != B_OK)
				break;
			bdaddr_t bdaddr = bdaddrUtils::FromString(address);
			for (int32 i = 0; i < fRemoteList->CountItems(); i++) {
				DeviceListItem* item
					= static_cast<DeviceListItem*>(fRemoteList->ItemAt(i));
				if (bdaddrUtils::Compare(item->Device()->GetBluetoothAddress(),
						bdaddr)) {
					if (item->SetServices(*message))
						fRemoteList->InvalidateItem(i);
					break;
				}
			}
			break;
		}

		case kMsgAddToRemoteList:
		{
			int32 index = fRemoteList->CurrentSelection(0);
			DeviceListItem* item = (DeviceListItem*) fRemoteList->RemoveItem(index);
			if (item == NULL)
				break;

			// a device stays in pairing mode only for a short time: stop the
			// inquiry and pair it right away
			if (fScanning)
				fDiscoveryAgent->CancelInquiry(fDiscoveryListener);
			fScanning = false;
			fRetrieving = false;

			item->SetShowAddress(false);
			BMessage message(kMsgAddToRemoteList);
			message.AddPointer("device", item);
			message.AddBool("pair", true);

			be_app->PostMessage(&message);
			// TODO: all others listitems can be deleted
			PostMessage(B_QUIT_REQUESTED);
		}
		break;

		case kMsgSelected:
			UpdateListStatus();
		break;

		case kMsgStart:
		{
			int32 status = B_OK;
			message->FindInt32("status", &status);
			if (status != B_OK) {
				// refused: one already runs, or the controller cannot
				if (!fScanning) {
					fScanProgress->SetTrailingText(
						B_TRANSLATE("The scan could not start"));
					fScanButton->SetEnabled(true);
				}
				break;
			}
		}
			fScanProgress->Reset(B_TRANSLATE("Scanning progress:"));
			fScanProgress->SetTo(1);
			fScanProgress->SetTrailingText(B_TRANSLATE("Starting scan" B_UTF8_ELLIPSIS));
			fScanProgress->SetBarColor(activeColor);

			fAddButton->SetEnabled(false);
			fScanButton->SetEnabled(false);
			fCancelButton->SetEnabled(true);

			// a few more: the end of the inquiry may get lost (kMsgSecond)
			BMessageRunner::StartSending(fMessenger, fSecondsMessage, 1000000,
				(int32)timer + 6);

			scanningTime = 1;
			fScanning = true;

		break;

		case kMsgFinish:

			retrievalIndex = 0;
			fScanning = false;
			fRetrieving = true;
			labelPlaced = false;
			fCancelButton->SetEnabled(false);
			fScanProgress->SetTo(100);
			fScanProgress->SetTrailingText(B_TRANSLATE("Retrieving names" B_UTF8_ELLIPSIS));
			BMessageRunner::StartSending(fMessenger, fRetrieveMessage, 1000000, 1);

		break;

		case kMsgCancel:

			fDiscoveryAgent->CancelInquiry(fDiscoveryListener);
			retrievalIndex = 0;
			fScanning = false;
			fRetrieving = true;
			labelPlaced = false;
			fCancelButton->SetEnabled(false);
			fScanProgress->SetTo(100);
			fScanProgress->SetTrailingText(B_TRANSLATE("Canceling scan" B_UTF8_ELLIPSIS));
			BMessageRunner::StartSending(fMessenger, fRetrieveMessage, 1000000, 1);

		break;

		case kMsgSecond:
			if (fScanning && scanningTime >= timer + 5) {
				// The controller ends an inquiry on its own: its end got lost
				// (an event dropped, among the many results of a busy place).
				// The panel stayed at "1 s remaining" for good; the inquiry is
				// stopped and the names are read all the same.
				PostMessage(kMsgCancel);
				break;
			}
			if (fScanning && scanningTime >= timer) {
				scanningTime++;
				break;
			}
			if (fScanning && scanningTime < timer) {
				// TODO should not be needed if SetMaxValue works...
				fScanProgress->SetTo(scanningTime * 100 / timer);

				BString text(B_TRANSLATE("%secs% remaining"));
				BString elapsedTime;
				BDurationFormat format;
				format.Format(elapsedTime, 0, (int)(timer - scanningTime) * 1000000LL);
				text.ReplaceFirst("%secs%", elapsedTime);
				fScanProgress->SetTrailingText(text);

				scanningTime = scanningTime + 1;
			}
		break;

		case kMsgRetrieve:

			if (fRetrieving) {

				// The rows know their devices: the list of the kit is emptied
				// at another moment, its places are not those of the rows.
				DeviceListItem* row = static_cast<DeviceListItem*>(
					fRemoteList->ItemAt(retrievalIndex));
				if (row != NULL) {

					if (!labelPlaced) {

						labelPlaced = true;
						BString progressText(B_TRANSLATE("Retrieving name of '%1'"));

						BString namestr;
						namestr << bdaddrUtils::ToString(
							row->Device()->GetBluetoothAddress());
						progressText.ReplaceFirst("%1", namestr.String());
						fScanProgress->SetTrailingText(progressText.String());

					} else {
						// Really erally expensive operation should be done in a separate thread
						// once Haiku gets a BarberPole in API replacing the progress bar
						row->SetDevice(row->Device());
						fRemoteList->InvalidateItem(retrievalIndex);

						retrievalIndex++;
						labelPlaced = false;
					}

					BMessageRunner::StartSending(fMessenger, fRetrieveMessage, 500000, 1);

				} else {

					fRetrieving = false;
					retrievalIndex = 0;

					fScanProgress->SetBarColor(ui_color(B_PANEL_BACKGROUND_COLOR));
					fScanProgress->SetTrailingText(B_TRANSLATE("Scan finished"));
					fScanButton->SetEnabled(true);
					UpdateListStatus();
				}
			}

		break;

		default:
			BWindow::MessageReceived(message);
			break;
	}
}


void
InquiryPanel::_EmptyList()
{
	while (BListItem* item = fRemoteList->RemoveItem((int32)0))
		delete item;
}


void
InquiryPanel::UpdateListStatus(void)
{
	// the device can be paired as soon as it is found
	if (fRemoteList->CurrentSelection() < 0)
		fAddButton->SetEnabled(false);
	else
		fAddButton->SetEnabled(true);
}


bool
InquiryPanel::QuitRequested(void)
{
	if (fScanning)
		fDiscoveryAgent->CancelInquiry(fDiscoveryListener);

	if (fDiscoveryListener != NULL && fDiscoveryListener->Lock())
		fDiscoveryListener->Quit();

	return true;
}
