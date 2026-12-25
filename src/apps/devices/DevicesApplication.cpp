/*
 * Copyright 2008-2009 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT license.
 *
 * Authors:
 *		Pieter Panman
 */

#include <math.h>

#include <Alert.h>
#include <Application.h>
#include <Catalog.h>
#include <File.h>
#include <FindDirectory.h>
#include <LayoutBuilder.h>
#include <Path.h>
#include <TextView.h>

#include "DevicesView.h"

#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "DevicesApplication"

// The window's minimum size at 100%, scaled: it covers the pixels a window of
// this size covers at 100%, as BWindow scales frames.
static BSize
min_window_size()
{
	const float scaling = ui_scale();
	return BSize(roundf(641 * scaling) - 1, roundf(361 * scaling) - 1);
}


class DevicesApplication : public BApplication {
public:
								DevicesApplication();
};


class DevicesWindow : public BWindow {
public:
								DevicesWindow();
	virtual	void				MessageReceived(BMessage* message);
	virtual	bool				QuitRequested();
private:
			status_t			_OpenSettings(BFile& file, uint32 mode);
			status_t			_LoadSettings(BMessage& settings);
			status_t			_SaveSettings();

			DevicesView*		fDevicesView;
};


DevicesApplication::DevicesApplication()
	:
	BApplication("application/x-vnd.Haiku-Devices")
{
	DevicesWindow* window = new DevicesWindow();
	window->Show();
}


DevicesWindow::DevicesWindow()
	:
	BWindow(BRect(50, 50, 960, 540), B_TRANSLATE_SYSTEM_NAME("Devices"),
		B_TITLED_WINDOW, B_ASYNCHRONOUS_CONTROLS  | B_AUTO_UPDATE_SIZE_LIMITS
			| B_QUIT_ON_WINDOW_CLOSE)
{
	BMessage settings;
	_LoadSettings(settings);

	int32 orderBy = ORDER_BY_CATEGORY;
	settings.FindInt32("sort_by", &orderBy);

	BLayoutBuilder::Group<>(this, B_VERTICAL)
		.SetInsets(0)
		.Add(fDevicesView = new DevicesView((OrderByType)orderBy));
	GetLayout()->SetExplicitMinSize(min_window_size());

	BRect frame;
	if (settings.FindRect("window_frame", &frame) == B_OK) {
		if (settings.GetBool("window_size_at_100%")) {
			// the size is saved at 100%, older settings have it in pixels
			const float scaling = ui_scale();
			frame.right = roundf(frame.left
				+ (frame.Width() + 1) * scaling - 1);
			frame.bottom = roundf(frame.top
				+ (frame.Height() + 1) * scaling - 1);
		}
		MoveTo(frame.LeftTop());
		ResizeTo(frame.Width(), frame.Height());
		MoveOnScreen(B_MOVE_IF_PARTIALLY_OFFSCREEN);
	} else {
		// the default size is at 100%
		const float scaling = ui_scale();
		ResizeTo(roundf((Frame().Width() + 1) * scaling) - 1,
			roundf((Frame().Height() + 1) * scaling) - 1);
		CenterOnScreen();
	}
}


bool
DevicesWindow::QuitRequested()
{
	_SaveSettings();
	return true;
}


void
DevicesWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgRefresh:
		case kMsgReportCompatibility:
		case kMsgGenerateSysInfo:
		case kMsgSelectionChanged:
		case kMsgOrderBus:
		case kMsgOrderCategory:
		case kMsgOrderConnection:
		case kMsgReboot:
		case kMsgToggleDriver:
		case kMsgFilterChanged:
		case kMsgClearFilter:
			fDevicesView->MessageReceived(message);
			break;

		case B_FONTS_UPDATED:
			GetLayout()->SetExplicitMinSize(min_window_size());
			BWindow::MessageReceived(message);
			break;

		default:
			BWindow::MessageReceived(message);
			break;
	}
}


status_t
DevicesWindow::_OpenSettings(BFile& file, uint32 mode)
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK)
		return B_ERROR;

	path.Append("Devices_settings");

	return file.SetTo(path.Path(), mode);
}


status_t
DevicesWindow::_LoadSettings(BMessage& settings)
{
	BFile file;
	status_t status = _OpenSettings(file, B_READ_ONLY);
	if (status != B_OK)
		return status;

	return settings.Unflatten(&file);
}


status_t
DevicesWindow::_SaveSettings()
{
	BFile file;
	status_t status = _OpenSettings(file, B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	if (status != B_OK)
		return status;

	// the size at 100%, the position on screen
	BRect frame = Frame();
	const float scaling = ui_scale();
	frame.right = frame.left + (frame.Width() + 1) / scaling - 1;
	frame.bottom = frame.top + (frame.Height() + 1) / scaling - 1;

	BMessage settings('devs');
	status = settings.AddRect("window_frame", frame);
	if (status == B_OK)
		status = settings.AddBool("window_size_at_100%", true);
	if (status == B_OK)
		status = settings.AddInt32("sort_by", (int32)fDevicesView->OrderBy());

	if (status == B_OK)
		status = settings.Flatten(&file);

	return status;
}


int
main()
{
	DevicesApplication app;
	app.Run();
	return 0;
}
