/*
 * Copyright 2019, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Author:
 *		Preetpal Kaur <preetpalok123@gmail.com>
 */


#include "Input.h"

#include <GroupLayout.h>
#include <GroupLayoutBuilder.h>
#include <InterfaceDefs.h>

#include <math.h>

#include "InputConstants.h"
#include "InputDeviceView.h"
#include "InputTouchpadPrefView.h"
#include "InputWindow.h"


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "InputApplication"

const char* kSignature = "application/x-vnd.Haiku-Input";


InputApplication::InputApplication()
	:
	BApplication(kSignature),
	fIcons()
{
	// the size at 100% scaled, since the window is wider than its layout needs
	const float scale = ui_scale();
	BRect rect(0, 0, roundf(601 * scale) - 1, roundf(501 * scale) - 1);
	fWindow = new InputWindow(rect);
	DeviceListItemView::SetIcons(&fIcons);
	fWindow->Show();
}


void
InputApplication::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgMouseType:
		case kMsgMouseMap:
		case kMsgMouseFocusMode:
		case kMsgFollowsMouseMode:
		case kMsgAcceptFirstClick:
		case kMsgDoubleClickSpeed:
		case kMsgMouseSpeed:
		case kMsgAccelerationFactor:
		case kMsgDefaults:
		case kMsgRevert:
		{
			fWindow->PostMessage(message);
			break;
		}
		case SCROLL_AREA_CHANGED:
		case SCROLL_CONTROL_CHANGED:
		case TAP_CONTROL_CHANGED:
		case PAD_SPEED_CHANGED:
		case PAD_ACCELERATION_CHANGED:
		case DEFAULT_SETTINGS:
		case REVERT_SETTINGS:
		{
			fWindow->PostMessage(message);
			break;
		}
		case kMsgSliderrepeatrate:
		case kMsgSliderdelayrate:
		{
			fWindow->PostMessage(message);
			break;
		}
		case kMsgSelectDevice:
			fWindow->PostMessage(message);
			fWindow->Activate();
			break;
		default:
			BApplication::MessageReceived(message);
	}
};


int
main(int /*argc*/, char** /*argv*/)
{
	InputApplication app;
	app.Run();

	return 0;
}
