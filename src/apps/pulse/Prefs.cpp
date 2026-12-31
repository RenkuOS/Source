//****************************************************************************************
//
//	File:		Prefs.cpp
//
//	Written by:	Daniel Switkin
//
//	Copyright 1999, Be Incorporated
//
//****************************************************************************************

#include "Prefs.h"

#include <stdio.h>
#include <string.h>

#include <FindDirectory.h>
#include <OS.h>
#include <Path.h>
#include <Screen.h>

#include "Common.h"
#include "PulseApp.h"


Prefs::Prefs()
	:
	fFatalError(false)
{
	BPath path;
	find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	path.Append("Pulse_settings");
	fFile = new BFile(path.Path(), B_READ_WRITE | B_CREATE_FILE);
	if (fFile->InitCheck() != B_OK) {
		// try to open read-only
		if (fFile->SetTo(path.Path(), B_READ_ONLY) != B_OK)
			fFatalError = true;
	}

	// Every setting that cannot be read gets its default value
	int i = NORMAL_WINDOW_MODE;
	GetInt("window_mode", &window_mode, &i);

	// These three prefs require a connection to the app_server
	BRect r = GetNormalWindowRect();
	GetRect("normal_window_rect", &normal_window_rect, &r);
	// While normal window position is under user control, size is not.
	// Width is fixed and height must be dynamically computed each time,
	// as number of CPUs could change since boot.
	ComputeNormalWindowSize();

	r = GetMiniWindowRect();
	GetRect("mini_window_rect", &mini_window_rect, &r);

	r.Set(100, 100, 415, 329);
	GetRect("prefs_window_rect", &prefs_window_rect, &r);

	i = DEFAULT_NORMAL_BAR_COLOR;
	GetInt("normal_bar_color", &normal_bar_color, &i);

	i = DEFAULT_MINI_ACTIVE_COLOR;
	GetInt("mini_active_color", &mini_active_color, &i);

	i = DEFAULT_MINI_IDLE_COLOR;
	GetInt("mini_idle_color", &mini_idle_color, &i);

	i = DEFAULT_MINI_FRAME_COLOR;
	GetInt("mini_frame_color", &mini_frame_color, &i);

	i = DEFAULT_DESKBAR_ACTIVE_COLOR;
	GetInt("deskbar_active_color", &deskbar_active_color, &i);

	i = DEFAULT_DESKBAR_IDLE_COLOR;
	GetInt("deskbar_idle_color", &deskbar_idle_color, &i);

	i = DEFAULT_DESKBAR_FRAME_COLOR;
	GetInt("deskbar_frame_color", &deskbar_frame_color, &i);

	bool b = DEFAULT_NORMAL_FADE_COLORS;
	GetBool("normal_fade_colors", &normal_fade_colors, &b);

	// Use the default size unless it would prevent having at least
	// a one pixel wide display per CPU... this will only happen with > quad
	i = DEFAULT_DESKBAR_ICON_WIDTH;
	if (i < GetMinimumViewWidth())
		i = GetMinimumViewWidth();
	GetInt("deskbar_icon_width", &deskbar_icon_width, &i);
}


Prefs::~Prefs()
{
	delete fFile;
}


float
Prefs::GetNormalWindowHeight()
{
	system_info sys_info;
	get_system_info(&sys_info);

	float height = PROGRESS_MTOP + PROGRESS_MBOTTOM
		+ sys_info.cpu_count * ITEM_OFFSET;
	if (PULSEVIEW_MIN_HEIGHT > height)
		height = PULSEVIEW_MIN_HEIGHT;

	return height;
}


void
Prefs::ComputeNormalWindowSize()
{
	normal_window_rect.right = normal_window_rect.left + PULSEVIEW_WIDTH;
	normal_window_rect.bottom = normal_window_rect.top + GetNormalWindowHeight();
}


BRect
Prefs::GetNormalWindowRect()
{
	// Dock the window in the lower right hand corner just like the original
	BRect r(0, 0, PULSEVIEW_WIDTH, GetNormalWindowHeight());
	BRect screen_rect = BScreen(B_MAIN_SCREEN_ID).Frame();
	r.OffsetTo(screen_rect.right - r.Width() - 5, screen_rect.bottom - r.Height() - 5);
	return r;
}


BRect
Prefs::GetMiniWindowRect()
{
	// Lower right hand corner by default
	BRect screen_rect = BScreen(B_MAIN_SCREEN_ID).Frame();
	screen_rect.left = screen_rect.right - 30;
	screen_rect.top = screen_rect.bottom - 150;
	screen_rect.OffsetBy(-5, -5);
	return screen_rect;
}


void
Prefs::GetInt(const char *name, int *value, int *defaultvalue)
{
	ssize_t size = fFile->ReadAttr(name, B_INT32_TYPE, 0, value, 4);
	if (size == 4)
		return;

	*value = *defaultvalue;
	if (size == B_ENTRY_NOT_FOUND || size >= 0) {
		// Missing or damaged, write the default value
		if (fFile->WriteAttr(name, B_INT32_TYPE, 0, defaultvalue, 4) < 0) {
			printf("WriteAttr on %s died\n", name);
			fFatalError = true;
		}
	} else {
		printf("Unknown error reading %s:\n%s\n", name, strerror(size));
		fFatalError = true;
	}
}


void
Prefs::GetBool(const char *name, bool *value, bool *defaultvalue)
{
	ssize_t size = fFile->ReadAttr(name, B_BOOL_TYPE, 0, value, 1);
	if (size == 1)
		return;

	*value = *defaultvalue;
	if (size == B_ENTRY_NOT_FOUND || size >= 0) {
		// Missing or damaged, write the default value
		if (fFile->WriteAttr(name, B_BOOL_TYPE, 0, defaultvalue, 1) < 0) {
			printf("WriteAttr on %s died\n", name);
			fFatalError = true;
		}
	} else {
		printf("Unknown error reading %s:\n%s\n", name, strerror(size));
		fFatalError = true;
	}
}


void
Prefs::GetRect(const char *name, BRect *value, BRect *defaultvalue)
{
	ssize_t size = fFile->ReadAttr(name, B_RECT_TYPE, 0, value, sizeof(BRect));
	if (size == (ssize_t)sizeof(BRect))
		return;

	*value = *defaultvalue;
	if (size == B_ENTRY_NOT_FOUND || size >= 0) {
		// Missing or damaged, write the default value
		if (fFile->WriteAttr(name, B_RECT_TYPE, 0, defaultvalue, sizeof(BRect)) < 0) {
			printf("WriteAttr on %s died\n", name);
			fFatalError = true;
		}
	} else {
		printf("Unknown error reading %s:\n%s\n", name, strerror(size));
		fFatalError = true;
	}
}


bool
Prefs::PutInt(const char *name, int *value)
{
	status_t err = fFile->WriteAttr(name, B_INT32_TYPE, 0, value, 4);
	if (err < 0) {
		printf("Unknown error writing %s:\n%s\n", name, strerror(err));
		fFatalError = true;
		return false;
	}
	return true;
}


bool
Prefs::PutBool(const char *name, bool *value)
{
	status_t err = fFile->WriteAttr(name, B_BOOL_TYPE, 0, value, 1);
	if (err < 0) {
		printf("Unknown error writing %s:\n%s\n", name, strerror(err));
		fFatalError = true;
		return false;
	}
	return true;
}


bool
Prefs::PutRect(const char *name, BRect *value)
{
	status_t err = fFile->WriteAttr(name, B_RECT_TYPE, 0, value, sizeof(BRect));
	if (err < 0) {
		printf("Unknown error writing %s:\n%s\n", name, strerror(err));
		fFatalError = true;
		return false;
	}
	return true;
}


bool
Prefs::Save()
{
	if (fFatalError)
		return false;

	if (!PutInt("window_mode", &window_mode)
		|| !PutRect("normal_window_rect", &normal_window_rect)
		|| !PutRect("mini_window_rect", &mini_window_rect)
		|| !PutRect("prefs_window_rect", &prefs_window_rect)
		|| !PutInt("normal_bar_color", &normal_bar_color)
		|| !PutInt("mini_active_color", &mini_active_color)
		|| !PutInt("mini_idle_color", &mini_idle_color)
		|| !PutInt("mini_frame_color", &mini_frame_color)
		|| !PutInt("deskbar_active_color", &deskbar_active_color)
		|| !PutInt("deskbar_idle_color", &deskbar_idle_color)
		|| !PutInt("deskbar_frame_color", &deskbar_frame_color)
		|| !PutBool("normal_fade_colors", &normal_fade_colors)
		|| !PutInt("deskbar_icon_width", &deskbar_icon_width))
		return false;

	return true;
}

