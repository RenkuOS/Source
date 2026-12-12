/*
Open Tracker License

Terms and Conditions

Copyright (c) 1991-2000, Be Incorporated. All rights reserved.

Permission is hereby granted, free of charge, to any person obtaining a copy of
this software and associated documentation files (the "Software"), to deal in
the Software without restriction, including without limitation the rights to
use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
of the Software, and to permit persons to whom the Software is furnished to do
so, subject to the following conditions:

The above copyright notice and this permission notice applies to all licensees
and shall be included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF TITLE, MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
BE INCORPORATED BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN
AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF, OR IN CONNECTION
WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

Except as contained in this notice, the name of Be Incorporated shall not be
used in advertising or otherwise to promote the sale, use or other dealings in
this Software without prior written authorization from Be Incorporated.

Tracker(TM), Be(R), BeOS(R), and BeIA(TM) are trademarks or registered
trademarks of Be Incorporated in the United States and other countries. Other
brand product names are registered trademarks or trademarks of their respective
holders.
All rights reserved.
*/


#include "BarApp.h"

#include <algorithm>

#include <locale.h>
#include <math.h>
#include <strings.h>

#include <AppFileInfo.h>
#include <Autolock.h>
#include <Bitmap.h>
#include <Catalog.h>
#include <ControlLook.h>
#include <Debug.h>
#include <Directory.h>
#include <Dragger.h>
#include <File.h>
#include <FindDirectory.h>
#include <IconUtils.h>
#include <Locale.h>
#include <Message.h>
#include <Messenger.h>
#include <Mime.h>
#include <Path.h>
#include <Roster.h>

#include <DeskbarPrivate.h>
#include <RosterPrivate.h>
#include "tracker_private.h"

#include "BarView.h"
#include "BarWindow.h"
#include "DeskbarUtils.h"
#include "FSUtils.h"
#include "PreferencesWindow.h"
#include "ResourceSet.h"
#include "StatusView.h"
#include "Switcher.h"

#include "icons.h"

#include <algorithm>
#include <math.h>
#include <new>
#include <string.h>


static BBitmap*
ExtractCustomIcon(const BMessage* message)
{
	int32 width = 0;
	int32 height = 0;
	const void* rawData = NULL;
	ssize_t rawSize = 0;
	if (message->FindInt32("width", &width) != B_OK
		|| message->FindInt32("height", &height) != B_OK
		|| message->FindData("rgba", B_RAW_TYPE, &rawData, &rawSize) != B_OK) {
		return NULL;
	}
	if (width <= 0 || height <= 0 || width > 128 || height > 128
		|| rawData == NULL) {
		return NULL;
	}
	const ssize_t rowBytes = (ssize_t)width * 4;
	if (rawSize != rowBytes * (ssize_t)height)
		return NULL;

	BBitmap* bitmap = new(std::nothrow) BBitmap(
		BRect(0, 0, width - 1, height - 1), B_RGBA32);
	if (bitmap == NULL || bitmap->InitCheck() != B_OK) {
		delete bitmap;
		return NULL;
	}

	const uint8* src = static_cast<const uint8*>(rawData);
	uint8* dst = static_cast<uint8*>(bitmap->Bits());
	const int32 dstBpr = bitmap->BytesPerRow();
	if (dst == NULL || dstBpr < rowBytes
		|| bitmap->BitsLength() < (size_t)height * (size_t)dstBpr) {
		delete bitmap;
		return NULL;
	}
	for (int32 y = 0; y < height; y++)
		memcpy(dst + y * dstBpr, src + y * rowBytes, rowBytes);

	return bitmap;
}


static bool
ScaleBitmapRGBA32(const BBitmap* src, BBitmap* dst)
{
	if (src == NULL || dst == NULL || src->InitCheck() != B_OK
		|| dst->InitCheck() != B_OK || src->ColorSpace() != B_RGBA32
		|| dst->ColorSpace() != B_RGBA32) {
		return false;
	}
	const int32 srcW = src->Bounds().IntegerWidth() + 1;
	const int32 srcH = src->Bounds().IntegerHeight() + 1;
	const int32 dstW = dst->Bounds().IntegerWidth() + 1;
	const int32 dstH = dst->Bounds().IntegerHeight() + 1;
	const uint8* srcBits = (const uint8*)src->Bits();
	uint8* dstBits = (uint8*)dst->Bits();
	const int32 srcBpr = src->BytesPerRow();
	const int32 dstBpr = dst->BytesPerRow();
	if (srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0 || srcBits == NULL
		|| dstBits == NULL || srcBpr < srcW * 4 || dstBpr < dstW * 4
		|| src->BitsLength() < (size_t)srcH * (size_t)srcBpr
		|| dst->BitsLength() < (size_t)dstH * (size_t)dstBpr) {
		return false;
	}

	// Preserve aspect ratio by letterboxing non-square icons into dst.
	int32 scaledW = dstW;
	int32 scaledH = dstH;
	if ((int64)srcW * dstH >= (int64)srcH * dstW) {
		scaledH = std::max((int32)1,
			(int32)(((int64)srcH * dstW + srcW / 2) / srcW));
	} else {
		scaledW = std::max((int32)1,
			(int32)(((int64)srcW * dstH + srcH / 2) / srcH));
	}
	const int32 offsetX = (dstW - scaledW) / 2;
	const int32 offsetY = (dstH - scaledH) / 2;

	for (int32 y = 0; y < dstH; y++)
		memset(dstBits + y * dstBpr, 0, (size_t)dstW * 4);

	if (srcW == scaledW && srcH == scaledH) {
		for (int32 y = 0; y < scaledH; y++) {
			memcpy(dstBits + (offsetY + y) * dstBpr + offsetX * 4,
				srcBits + y * srcBpr, (size_t)scaledW * 4);
		}
		return true;
	}

	if (srcW >= scaledW && srcH >= scaledH) {
		// Premultiplied area/box downsampling preserves crisp anti-aliased edges.
		for (int32 dy = 0; dy < scaledH; dy++) {
			const int32 y0 = (dy * srcH) / scaledH;
			const int32 y1 = std::min(srcH,
				std::max(y0 + 1, ((dy + 1) * srcH + scaledH - 1) / scaledH));
			uint8* drow = dstBits + (offsetY + dy) * dstBpr + offsetX * 4;
			for (int32 dx = 0; dx < scaledW; dx++) {
				const int32 x0 = (dx * srcW) / scaledW;
				const int32 x1 = std::min(srcW,
					std::max(x0 + 1,
						((dx + 1) * srcW + scaledW - 1) / scaledW));
				uint64 sumB = 0;
				uint64 sumG = 0;
				uint64 sumR = 0;
				uint64 sumA = 0;
				uint64 count = 0;
				for (int32 sy = y0; sy < y1; sy++) {
					const uint8* srow = srcBits + sy * srcBpr;
					for (int32 sx = x0; sx < x1; sx++) {
						const uint8* px = srow + sx * 4;
						const uint64 a = px[3];
						sumB += (uint64)px[0] * a;
						sumG += (uint64)px[1] * a;
						sumR += (uint64)px[2] * a;
						sumA += a;
						count++;
					}
				}
				uint8* dp = drow + dx * 4;
				if (count > 0 && sumA > 0) {
					dp[0] = (uint8)std::min((uint64)255,
						(sumB + sumA / 2) / sumA);
					dp[1] = (uint8)std::min((uint64)255,
						(sumG + sumA / 2) / sumA);
					dp[2] = (uint8)std::min((uint64)255,
						(sumR + sumA / 2) / sumA);
					dp[3] = (uint8)std::min((uint64)255,
						(sumA + count / 2) / count);
				} else {
					dp[0] = dp[1] = dp[2] = dp[3] = 0;
				}
			}
		}
		return true;
	}

	// Premultiplied bilinear interpolation for upscaling or mixed-axis scaling.
	for (int32 dy = 0; dy < scaledH; dy++) {
		const float fy = ((float)dy + 0.5f) * (float)srcH / (float)scaledH
			- 0.5f;
		const int32 y0 = std::max((int32)0,
			std::min(srcH - 1, (int32)floorf(fy)));
		const int32 y1 = std::min(srcH - 1, y0 + 1);
		const float wy = std::max(0.0f, std::min(1.0f, fy - (float)y0));
		uint8* drow = dstBits + (offsetY + dy) * dstBpr + offsetX * 4;
		for (int32 dx = 0; dx < scaledW; dx++) {
			const float fx = ((float)dx + 0.5f) * (float)srcW / (float)scaledW
				- 0.5f;
			const int32 x0 = std::max((int32)0,
				std::min(srcW - 1, (int32)floorf(fx)));
			const int32 x1 = std::min(srcW - 1, x0 + 1);
			const float wx = std::max(0.0f, std::min(1.0f, fx - (float)x0));

			const uint8* p00 = srcBits + y0 * srcBpr + x0 * 4;
			const uint8* p10 = srcBits + y0 * srcBpr + x1 * 4;
			const uint8* p01 = srcBits + y1 * srcBpr + x0 * 4;
			const uint8* p11 = srcBits + y1 * srcBpr + x1 * 4;
			const float w00 = (1.0f - wx) * (1.0f - wy);
			const float w10 = wx * (1.0f - wy);
			const float w01 = (1.0f - wx) * wy;
			const float w11 = wx * wy;

			const float a00 = p00[3] * w00;
			const float a10 = p10[3] * w10;
			const float a01 = p01[3] * w01;
			const float a11 = p11[3] * w11;
			const float sumA = a00 + a10 + a01 + a11;
			uint8* dp = drow + dx * 4;
			if (sumA > 0.001f) {
				for (int32 c = 0; c < 3; c++) {
					float v = (p00[c] * a00 + p10[c] * a10 + p01[c] * a01
						+ p11[c] * a11) / sumA;
					dp[c] = (uint8)std::max(0.0f, std::min(255.0f, v + 0.5f));
				}
				dp[3] = (uint8)std::max(0.0f, std::min(255.0f, sumA + 0.5f));
			} else {
				dp[0] = dp[1] = dp[2] = dp[3] = 0;
			}
		}
	}
	return true;
}


BLocker TBarApp::sSubscriberLock;
BList TBarApp::sBarTeamInfoList;
BList TBarApp::sWindowIconCache;
BList TBarApp::sSubscribers;


const uint32 kShowDeskbarMenu		= 'BeMn';
const uint32 kShowTeamMenu			= 'TmMn';


int
main()
{
	setlocale(LC_ALL, "");
	TBarApp app;
	app.Run();

	return B_OK;
}


TBarApp::TBarApp()
	:
	BServer(kDeskbarSignature, true, NULL),
	fSettingsFile(NULL),
	fClockSettingsFile(NULL),
	fPreferencesWindow(NULL)
{
	InitSettings();
	InitIconPreloader();

	fBarWindow = new TBarWindow();
	fBarView = fBarWindow->BarView();

	be_roster->StartWatching(this);

	gLocalizedNamePreferred
		= BLocaleRoster::Default()->IsFilesystemTranslationPreferred();

	sBarTeamInfoList.MakeEmpty();

	BList teamList;
	int32 numTeams;
	be_roster->GetAppList(&teamList);
	numTeams = teamList.CountItems();
	for (int32 i = 0; i < numTeams; i++) {
		app_info appInfo;
		team_id tID = (addr_t)teamList.ItemAt(i);
		if (be_roster->GetRunningAppInfo(tID, &appInfo) == B_OK) {
			AddTeam(appInfo.team, appInfo.flags, appInfo.signature,
				&appInfo.ref);
		}
	}

	sWindowIconCache.MakeEmpty();
	for (int32 id = R_WindowShownIcon; id <= R_WindowHiddenSwitchIcon; id++) {
		if (id == R_ResizeIcon)
			continue;

		WindowIconCache* winCache = new WindowIconCache(id);
		_CacheWindowIcon(winCache);
		sWindowIconCache.AddItem(winCache);
	}

	sSubscribers.MakeEmpty();
	fSwitcherMessenger = BMessenger(new TSwitchManager());
	fBarWindow->Show();

	fBarWindow->Lock();
	fBarView->UpdatePlacement();
	fBarWindow->Unlock();

	// this messenger now targets the barview instead of the
	// statusview so that all additions to the tray
	// follow the same path
	fStatusViewMessenger = BMessenger(fBarWindow->FindView("BarView"));
}


TBarApp::~TBarApp()
{
	// Its thread would otherwise still be preloading icons, through
	// libbe's MIME database, while exit() destroys that database's static
	// objects: a double free in Deskbar as the system shuts down.
	StopIconPreloader();

	be_roster->StopWatching(this);

	int32 teamCount = sBarTeamInfoList.CountItems();
	for (int32 i = 0; i < teamCount; i++) {
		BarTeamInfo* barInfo = (BarTeamInfo*)sBarTeamInfoList.ItemAt(i);
		delete barInfo;
	}

	int32 subsCount = sSubscribers.CountItems();
	for (int32 i = 0; i < subsCount; i++) {
		BMessenger* messenger
			= static_cast<BMessenger*>(sSubscribers.ItemAt(i));
		delete messenger;
	}

	SaveSettings();

	delete fSettingsFile;
	delete fClockSettingsFile;
}


bool
TBarApp::QuitRequested()
{
	// don't allow the user to quit
	if (CurrentMessage() && CurrentMessage()->FindBool("shortcut")) {
		// but close the preferences window
		QuitPreferencesWindow();
		return false;
	}

	// system quitting, call inherited to notify all loopers
	fBarWindow->SaveSettings();
	BApplication::QuitRequested();
	return true;
}


void
TBarApp::SaveSettings()
{
	if (fSettingsFile->InitCheck() == B_OK) {
		fSettingsFile->Seek(0, SEEK_SET);
		BMessage prefs;
		prefs.AddBool("vertical", fSettings.vertical);
		prefs.AddBool("left", fSettings.left);
		prefs.AddBool("top", fSettings.top);
		prefs.AddInt32("state", fSettings.state);
		prefs.AddFloat("width", fSettings.width);
		prefs.AddFloat("minimum width", gMinimumWindowWidth);
		prefs.AddPoint("switcherLoc", fSettings.switcherLoc);
		prefs.AddBool("showClock", fSettings.showClock);
		// applications
		prefs.AddBool("trackerAlwaysFirst", fSettings.trackerAlwaysFirst);
		prefs.AddBool("sortRunningApps", fSettings.sortRunningApps);
		prefs.AddBool("superExpando", fSettings.superExpando);
		prefs.AddBool("expandNewTeams", fSettings.expandNewTeams);
		prefs.AddBool("hideLabels", fSettings.hideLabels);
		prefs.AddInt32("iconSize", fSettings.iconSize);
		// recent items
		prefs.AddBool("recentDocsEnabled", fSettings.recentDocsEnabled);
		prefs.AddBool("recentFoldersEnabled", fSettings.recentFoldersEnabled);
		prefs.AddBool("recentAppsEnabled", fSettings.recentAppsEnabled);
		prefs.AddInt32("recentDocsCount", fSettings.recentDocsCount);
		prefs.AddInt32("recentFoldersCount", fSettings.recentFoldersCount);
		prefs.AddInt32("recentAppsCount", fSettings.recentAppsCount);
		// window
		prefs.AddBool("alwaysOnTop", fSettings.alwaysOnTop);
		prefs.AddBool("autoRaise", fSettings.autoRaise);
		prefs.AddBool("autoHide", fSettings.autoHide);

		prefs.Flatten(fSettingsFile);
	}

	if (fClockSettingsFile->InitCheck() == B_OK) {
		fClockSettingsFile->Seek(0, SEEK_SET);
		BMessage prefs;
		prefs.AddBool("showSeconds", fClockSettings.showSeconds);
		prefs.AddBool("showDayOfWeek", fClockSettings.showDayOfWeek);
		prefs.AddBool("showTimeZone", fClockSettings.showTimeZone);

		prefs.Flatten(fClockSettingsFile);
	}
}


/*!	Returns the minimum window width at 100%.
*/
float
TBarApp::_InitMetrics()
{
	sIconGap = ceilf(be_control_look->DefaultLabelSpacing() / 3.0f);

	gDragRegionWidth = be_control_look->ComposeSpacing(B_USE_HALF_ITEM_SPACING);
	gDragWidth = ceilf(gDragRegionWidth * 0.6f);

	gMinReplicantHeight = gMinReplicantWidth =
		be_control_look->ComposeIconSize(B_MINI_ICON).IntegerWidth() + 1;

	// 1 pixel for left gutter
	// space for replicant tray (6 items)
	// 6 pixel drag region
	gMinimumTrayWidth = sIconGap + gMinReplicantWidth
		+ (kMinimumReplicantCount * sIconGap)
		+ (kMinimumReplicantCount * gMinReplicantWidth) + kGutter;

	gMinimumWindowWidth = kGutter + gMinimumTrayWidth + gDragRegionWidth;
	gMaximumWindowWidth = gMinimumWindowWidth * 2;

	const float scale = ui_scale();
	if (scale != 1.0f) {
		// At least the widths at 100% scaled, as the gutters stay one pixel
		// and the spacings are rounded at each scale.
		const float iconGap = ceilf(
			roundf(be_control_look->DefaultLabelSpacing() / scale) / 3.0f);
		const float dragRegionWidth = ceilf(
			roundf(be_control_look->DefaultItemSpacing() / scale) * 0.5f);
		const float replicantWidth = roundf(gMinReplicantWidth / scale);
		const float minimumWidth = kGutter + iconGap + replicantWidth
			+ kMinimumReplicantCount * (iconGap + replicantWidth) + kGutter
			+ dragRegionWidth;
		// a width covers one pixel more, which is what is scaled
		gMinimumWindowWidth = std::max(gMinimumWindowWidth,
			roundf((minimumWidth + 1) * scale) - 1);
		gMaximumWindowWidth = std::max(gMaximumWindowWidth,
			roundf((minimumWidth * 2 + 1) * scale) - 1);
		gMinimumTrayWidth = gMinimumWindowWidth - kGutter - gDragRegionWidth;
		return minimumWidth;
	}

	return gMinimumWindowWidth;
}


/*!	Returns \a width, set when the minimum width was \a oldMinimumWidth,
	for the current minimum width. Widths cover a pixel more, so that the
	bar covers exactly twice as many pixels at 200%.
*/
static float
scaled_width(float width, float oldMinimumWidth)
{
	return roundf((width + 1) * (gMinimumWindowWidth + 1)
		/ (oldMinimumWidth + 1)) - 1;
}


void
TBarApp::InitSettings()
{
	const float minimumWidth = _InitMetrics();

	// defaults
	desk_settings settings;
	settings.vertical = fDefaultSettings.vertical = true;
	settings.left = fDefaultSettings.left = false;
	settings.top = fDefaultSettings.top = true;
	settings.state = fDefaultSettings.state = kExpandoState;
	settings.width = fDefaultSettings.width = gMinimumWindowWidth;
	settings.switcherLoc = fDefaultSettings.switcherLoc = BPoint(5000, 5000);
	settings.showClock = fDefaultSettings.showClock = true;
	// applications
	settings.trackerAlwaysFirst = fDefaultSettings.trackerAlwaysFirst = true;
	settings.sortRunningApps = fDefaultSettings.sortRunningApps = false;
	settings.superExpando = fDefaultSettings.superExpando = false;
	settings.expandNewTeams = fDefaultSettings.expandNewTeams = false;
	settings.hideLabels = fDefaultSettings.hideLabels = false;
	settings.iconSize = fDefaultSettings.iconSize = kMinimumIconSize;
	// recent items
	settings.recentDocsEnabled = fDefaultSettings.recentDocsEnabled = true;
	settings.recentFoldersEnabled
		= fDefaultSettings.recentFoldersEnabled = true;
	settings.recentAppsEnabled = fDefaultSettings.recentAppsEnabled = true;
	settings.recentDocsCount = fDefaultSettings.recentDocsCount = 10;
	settings.recentFoldersCount = fDefaultSettings.recentFoldersCount = 10;
	settings.recentAppsCount = fDefaultSettings.recentAppsCount = 10;
	// window
	settings.alwaysOnTop = fDefaultSettings.alwaysOnTop = false;
	settings.autoRaise = fDefaultSettings.autoRaise = false;
	settings.autoHide = fDefaultSettings.autoHide = false;

	clock_settings clock;
	clock.showSeconds = false;
	clock.showDayOfWeek = false;
	clock.showTimeZone = false;

	BPath dirPath;
	const char* settingsFileName = "settings";
	const char* clockSettingsFileName = "clock_settings";

	find_directory(B_USER_DESKBAR_DIRECTORY, &dirPath, true);
		// just make it

	if (GetDeskbarSettingsDirectory(dirPath, true) == B_OK) {
		BPath filePath = dirPath;
		filePath.Append(settingsFileName);
		fSettingsFile = new BFile(filePath.Path(), O_RDWR);
		if (fSettingsFile->InitCheck() != B_OK) {
			BDirectory theDir(dirPath.Path());
			if (theDir.InitCheck() == B_OK)
				theDir.CreateFile(settingsFileName, fSettingsFile);
		}

		BMessage prefs;
		if (fSettingsFile->InitCheck() == B_OK
			&& prefs.Unflatten(fSettingsFile) == B_OK) {
			settings.vertical = prefs.GetBool("vertical",
				fDefaultSettings.vertical);
			settings.left = prefs.GetBool("left",
				fDefaultSettings.left);
			settings.top = prefs.GetBool("top",
				fDefaultSettings.top);
			settings.state = prefs.GetInt32("state",
				fDefaultSettings.state);
			settings.width = prefs.GetFloat("width",
				fDefaultSettings.width);
			// a width saved at another scale, as on a scale change; one
			// saved without its minimum width was saved at 100%
			settings.width = scaled_width(settings.width,
				prefs.GetFloat("minimum width", minimumWidth));
			settings.switcherLoc = prefs.GetPoint("switcherLoc",
				fDefaultSettings.switcherLoc);
			settings.showClock = prefs.GetBool("showClock",
				fDefaultSettings.showClock);
			// applications
			settings.trackerAlwaysFirst = prefs.GetBool("trackerAlwaysFirst",
				fDefaultSettings.trackerAlwaysFirst);
			settings.sortRunningApps = prefs.GetBool("sortRunningApps",
				fDefaultSettings.sortRunningApps);
			settings.superExpando = prefs.GetBool("superExpando",
				fDefaultSettings.superExpando);
			settings.expandNewTeams = prefs.GetBool("expandNewTeams",
				fDefaultSettings.expandNewTeams);
			settings.hideLabels = prefs.GetBool("hideLabels",
				fDefaultSettings.hideLabels);
			settings.iconSize = prefs.GetInt32("iconSize",
				fDefaultSettings.iconSize);
			// recent items
			settings.recentDocsEnabled = prefs.GetBool("recentDocsEnabled",
				fDefaultSettings.recentDocsEnabled);
			settings.recentFoldersEnabled
				= prefs.GetBool("recentFoldersEnabled",
					fDefaultSettings.recentFoldersEnabled);
			settings.recentAppsEnabled = prefs.GetBool("recentAppsEnabled",
				fDefaultSettings.recentAppsEnabled);
			settings.recentDocsCount = prefs.GetInt32("recentDocsCount",
				fDefaultSettings.recentDocsCount);
			settings.recentFoldersCount = prefs.GetInt32("recentFoldersCount",
				fDefaultSettings.recentFoldersCount);
			settings.recentAppsCount = prefs.GetInt32("recentAppsCount",
				fDefaultSettings.recentAppsCount);
			// window
			settings.alwaysOnTop = prefs.GetBool("alwaysOnTop",
				fDefaultSettings.alwaysOnTop);
			settings.autoRaise = prefs.GetBool("autoRaise",
				fDefaultSettings.autoRaise);
			settings.autoHide = prefs.GetBool("autoHide",
				fDefaultSettings.autoHide);
		}

		// constrain width setting within limits
		if (settings.width < gMinimumWindowWidth)
			settings.width = gMinimumWindowWidth;
		else if (settings.width > gMaximumWindowWidth)
			settings.width = gMaximumWindowWidth;

		filePath = dirPath;
		filePath.Append(clockSettingsFileName);
		fClockSettingsFile = new BFile(filePath.Path(), O_RDWR);
		if (fClockSettingsFile->InitCheck() != B_OK) {
			BDirectory theDir(dirPath.Path());
			if (theDir.InitCheck() == B_OK)
				theDir.CreateFile(clockSettingsFileName, fClockSettingsFile);
		}

		if (fClockSettingsFile->InitCheck() == B_OK
			&& prefs.Unflatten(fClockSettingsFile) == B_OK) {
			clock.showSeconds = prefs.GetBool("showSeconds", false);
			clock.showDayOfWeek = prefs.GetBool("showDayOfWeek", false);
			clock.showTimeZone = prefs.GetBool("showTimeZone", false);
		}
	}

	fSettings = settings;

	// what the width is scaled from on a scale change
	fBaseWidth = fScaledWidth = fSettings.width;
	fBaseMinimumWidth = gMinimumWindowWidth;
	fClockSettings = clock;
}


void
TBarApp::MessageReceived(BMessage* message)
{
	switch (message->what) {
		// BDeskbar originating messages we can handle
		case kMsgIsAlwaysOnTop:
		{
			BMessage reply('rply');
			reply.AddBool("always on top", fSettings.alwaysOnTop);
			message->SendReply(&reply);
			break;
		}
		case kMsgIsAutoRaise:
		{
			BMessage reply('rply');
			reply.AddBool("auto raise", fSettings.autoRaise);
			message->SendReply(&reply);
			break;
		}
		case kMsgIsAutoHide:
		{
			BMessage reply('rply');
			reply.AddBool("auto hide", fSettings.autoHide);
			message->SendReply(&reply);
			break;
		}

		// pass rest of BDeskbar originating messages onto the window
		// (except for setters handled below)
		case kMsgLocation:
		case kMsgSetLocation:
		case kMsgIsExpanded:
		case kMsgExpand:
		case kMsgGetItemInfo:
		case kMsgHasItem:
		case kMsgCountItems:
		case kMsgMaxItemSize:
		case kMsgAddView:
		case kMsgRemoveItem:
		case kMsgAddAddOn:
			fBarWindow->PostMessage(message);
			break;

		case kConfigShow:
			ShowPreferencesWindow();
			break;

		case kConfigQuit:
			QuitPreferencesWindow();
			break;

		case kStateChanged:
			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(message);
			break;

		case kShowDeskbarMenu:
			if (fBarWindow->Lock()) {
				fBarWindow->ShowDeskbarMenu();
				fBarWindow->Unlock();
			}
			break;

		case kShowTeamMenu:
			if (fBarWindow->Lock()) {
				fBarWindow->ShowTeamMenu();
				fBarWindow->Unlock();
			}
			break;

		case kUpdateRecentCounts:
			int32 count;
			bool enabled;

			if (message->FindInt32("applications", &count) == B_OK)
				fSettings.recentAppsCount = count;
			if (message->FindBool("applicationsEnabled", &enabled) == B_OK)
				fSettings.recentAppsEnabled = enabled && count > 0;

			if (message->FindInt32("folders", &count) == B_OK)
				fSettings.recentFoldersCount = count;
			if (message->FindBool("foldersEnabled", &enabled) == B_OK)
				fSettings.recentFoldersEnabled = enabled && count > 0;

			if (message->FindInt32("documents", &count) == B_OK)
				fSettings.recentDocsCount = count;
			if (message->FindBool("documentsEnabled", &enabled) == B_OK)
				fSettings.recentDocsEnabled = enabled && count > 0;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);
			break;

		case B_SOME_APP_LAUNCHED:
		{
			team_id team = -1;
			message->FindInt32("be:team", &team);

			uint32 flags = 0;
			message->FindInt32("be:flags", (int32*)&flags);

			const char* signature = NULL;
			message->FindString("be:signature", &signature);

			entry_ref ref;
			message->FindRef("be:ref", &ref);

			AddTeam(team, flags, signature, &ref);
			break;
		}

		case kMsgSetTeamIcon:
		{
			status_t status = B_BAD_VALUE;
			team_id team = -1;
			status_t findTeam = message->FindInt32("team", &team);
			if (findTeam == B_NAME_NOT_FOUND)
				team = message->ReturnAddress().Team();
			else if (findTeam != B_OK)
				team = -1;

			if (team >= 0) {
				BBitmap* customIcon = ExtractCustomIcon(message);
				if (customIcon != NULL)
					status = SetTeamIcon(team, customIcon);
			}

			if (message->IsSourceWaiting()) {
				BMessage reply(B_REPLY);
				reply.AddInt32("error", status);
				message->SendReply(&reply);
			}
			break;
		}

		case B_SOME_APP_QUIT:
		{
			team_id team = -1;
			message->FindInt32("be:team", &team);
			RemoveTeam(team);
			break;
		}

		case B_ARCHIVED_OBJECT:
			// TODO: what's this???
			message->AddString("special", "Alex Osadzinski");
			fStatusViewMessenger.SendMessage(message);
			break;

		case kToggleDraggers:
			if (BDragger::AreDraggersDrawn())
				BDragger::HideAllDraggers();
			else
				BDragger::ShowAllDraggers();
			break;

		case kMsgAlwaysOnTop: // from BDeskbar
		case kAlwaysTop:
			fSettings.alwaysOnTop = !fSettings.alwaysOnTop;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);

			fBarWindow->SetFeel(fSettings.alwaysOnTop
				? B_FLOATING_ALL_WINDOW_FEEL
				: B_NORMAL_WINDOW_FEEL);
			break;

		case kMsgAutoRaise: // from BDeskbar
		case kAutoRaise:
			fSettings.autoRaise = fSettings.alwaysOnTop ? false
				: !fSettings.autoRaise;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);
			break;

		case kMsgAutoHide: // from BDeskbar
		case kAutoHide:
			fSettings.autoHide = !fSettings.autoHide;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);

			fBarWindow->Lock();
			fBarView->HideDeskbar(fSettings.autoHide);
			fBarWindow->Unlock();
			break;

		case kTrackerFirst:
			fSettings.trackerAlwaysFirst = !fSettings.trackerAlwaysFirst;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);

			// if mini mode we don't need to update the view
			if (fBarView->MiniState())
				break;

			fBarWindow->Lock();
			fBarView->PlaceApplicationBar();
			fBarWindow->Unlock();
			break;

		case kSortRunningApps:
			fSettings.sortRunningApps = !fSettings.sortRunningApps;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);

			// if mini mode we don't need to update the view
			if (fBarView->MiniState())
				break;

			fBarWindow->Lock();
			fBarView->PlaceApplicationBar();
			fBarWindow->Unlock();
			break;

		case kUnsubscribe:
		{
			BMessenger messenger;
			if (message->FindMessenger("messenger", &messenger) == B_OK)
				Unsubscribe(messenger);
			break;
		}

		case kSuperExpando:
			fSettings.superExpando = !fSettings.superExpando;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);

			// if mini mode we don't need to update the view
			if (fBarView->MiniState())
				break;

			fBarWindow->Lock();
			fBarView->PlaceApplicationBar();
			fBarWindow->Unlock();
			break;

		case kExpandNewTeams:
			fSettings.expandNewTeams = !fSettings.expandNewTeams;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);

			// if mini mode we don't need to update the view
			if (fBarView->MiniState())
				break;

			fBarWindow->Lock();
			fBarView->PlaceApplicationBar();
			fBarWindow->Unlock();
			break;

		case kHideLabels:
			fSettings.hideLabels = !fSettings.hideLabels;

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);

			// if mini mode we don't need to update the view
			if (fBarView->MiniState())
				break;

			fBarWindow->Lock();
			fBarView->PlaceApplicationBar();
			fBarWindow->Unlock();
			break;

		case kResizeTeamIcons:
		{
			int32 oldIconSize = fSettings.iconSize;
			int32 value;
			if (message->FindInt32("be:value", &value) != B_OK)
				break;

			int32 iconSize = value * kIconSizeInterval;
			fSettings.iconSize = iconSize;

			// pin icon size between min and max values
			if (fSettings.iconSize < kMinimumIconSize)
				fSettings.iconSize = kMinimumIconSize;
			else if (fSettings.iconSize > kMaximumIconSize)
				fSettings.iconSize = kMaximumIconSize;

			// don't resize if icon size hasn't changed
			if (fSettings.iconSize == oldIconSize)
				break;

			ResizeTeamIcons();

			if (fPreferencesWindow != NULL)
				fPreferencesWindow->PostMessage(kUpdatePreferences);

			// if mini mode we don't need to update the view
			if (fBarView->MiniState())
				break;

			fBarWindow->Lock();
			if (!fBarView->Vertical()) {
				// Must also resize the Deskbar menu and replicant tray in
				// horizontal mode
				fBarView->PlaceDeskbarMenu();
				fBarView->PlaceTray(false, false);
			}
			fBarView->PlaceApplicationBar();
			fBarWindow->Unlock();
			break;
		}

		case kScaleChanged:
		{
			const float oldMinimumWidth = gMinimumWindowWidth;
			_InitMetrics();
			const bool scaled = gMinimumWindowWidth != oldMinimumWidth;

			// a new decorator can have another tab height
			fBarWindow->Lock();
			const float oldTabHeight = fBarView->TabHeight();
			fBarView->UpdateTabHeight();
			const bool tabChanged = fBarView->TabHeight() != oldTabHeight;
			fBarWindow->Unlock();

			if (!scaled && !tabChanged)
				break;

			if (scaled) {
				// keep the width the user dragged the bar to, at the new
				// scale; scaled from where it was set, not from the last
				// scale, so that it doesn't drift by rounding
				if (fSettings.width != fScaledWidth) {
					fBaseWidth = fSettings.width;
					fBaseMinimumWidth = oldMinimumWidth;
				}
				fSettings.width = std::min(std::max(
					scaled_width(fBaseWidth, fBaseMinimumWidth),
					gMinimumWindowWidth), gMaximumWindowWidth);
				fScaledWidth = fSettings.width;

				ResizeTeamIcons();
			}

			fBarWindow->Lock();
			// app_server would hold the bar to the old scale's limits
			fBarWindow->SetSizeLimits();
			fBarView->ReplicantTray()->ScaleChanged();
			fBarView->UpdatePlacement();
			fBarWindow->Unlock();
			break;
		}

		case 'TASK':
			fSwitcherMessenger.SendMessage(message);
			break;

		case kSuspendSystem:
			// TODO: Call BRoster?
			break;

		case kRebootSystem:
		case kShutdownSystem:
		{
			bool reboot = (message->what == kRebootSystem);
			bool confirm;
			message->FindBool("confirm", &confirm);

			BRoster roster;
			BRoster::Private rosterPrivate(roster);
			status_t error = rosterPrivate.ShutDown(reboot, confirm, false);
			if (error != B_OK)
				fprintf(stderr, "Shutdown failed: %s\n", strerror(error));

			break;
		}

		case kShowSplash:
			run_be_about();
			break;

		case B_LOCALE_CHANGED:
		{
			BLocaleRoster::Default()->Refresh();

			bool localize;
			if (message->FindBool("filesys", &localize) == B_OK)
				gLocalizedNamePreferred = localize;
		}
		// fall-through

		case kRealignReplicants:
		case kShowHideTime:
		case kShowSeconds:
		case kShowDayOfWeek:
		case kShowTimeZone:
		case kGetClockSettings:
			fStatusViewMessenger.SendMessage(message);
				// Notify the replicant tray (through BarView) that the time
				// interval has changed and it should update the time view
				// and reflow the tray icons.
			break;

		default:
			BApplication::MessageReceived(message);
			break;
	}
}


void
TBarApp::RefsReceived(BMessage* refs)
{
	entry_ref ref;
	for (int32 i = 0; refs->FindRef("refs", i, &ref) == B_OK; i++) {
		BMessage refsReceived(B_REFS_RECEIVED);
		refsReceived.AddRef("refs", &ref);

		BEntry entry(&ref);
		if (!entry.IsDirectory())
			TrackerLaunch(&refsReceived, false);
	}
}


void
TBarApp::Subscribe(const BMessenger &subscriber, BList* list)
{
	// called when ExpandoMenuBar, TeamMenu or Switcher are built/rebuilt
	list->MakeEmpty();

	BAutolock autolock(sSubscriberLock);
	if (!autolock.IsLocked())
		return;

	int32 numTeams = sBarTeamInfoList.CountItems();
	for (int32 i = 0; i < numTeams; i++) {
		BarTeamInfo* barInfo = (BarTeamInfo*)sBarTeamInfoList.ItemAt(i);
		BarTeamInfo* newBarInfo = new(std::nothrow) BarTeamInfo(*barInfo);
		if (newBarInfo != NULL)
			list->AddItem(newBarInfo);
	}

	int32 subsCount = sSubscribers.CountItems();
	for (int32 i = 0; i < subsCount; i++) {
		BMessenger* messenger = (BMessenger*)sSubscribers.ItemAt(i);
		if (*messenger == subscriber)
			return;
	}

	sSubscribers.AddItem(new BMessenger(subscriber));
}


void
TBarApp::Unsubscribe(const BMessenger &subscriber)
{
	BAutolock autolock(sSubscriberLock);
	if (!autolock.IsLocked())
		return;

	int32 count = sSubscribers.CountItems();
	for (int32 i = 0; i < count; i++) {
		BMessenger* messenger = (BMessenger*)sSubscribers.ItemAt(i);
		if (*messenger == subscriber) {
			sSubscribers.RemoveItem(i);
			delete messenger;
			break;
		}
	}
}


BBitmap*
TBarApp::FetchTeamIcon(team_id team, int32 size)
{
	BAutolock autolock(sSubscriberLock);
	if (!autolock.IsLocked())
		return NULL;

	int32 teamCount = sBarTeamInfoList.CountItems();
	for (int32 i = 0; i < teamCount; i++) {
		BarTeamInfo* barInfo = (BarTeamInfo*)sBarTeamInfoList.ItemAt(i);
		if (barInfo->teams->HasItem((void*)(addr_t)team)) {
			if (_CacheTeamIcon(barInfo, size) != B_OK)
				return NULL;
			BBitmap* icon = barInfo->icon;

			// restore icon pointer back to setting
			if (size != fSettings.iconSize)
				_CacheTeamIcon(barInfo);

			return icon;
		}
	}

	return NULL;
}


BBitmap*
TBarApp::CopyTeamIcon(team_id team, int32 size)
{
	BAutolock autolock(sSubscriberLock);
	if (!autolock.IsLocked())
		return NULL;

	int32 teamCount = sBarTeamInfoList.CountItems();
	for (int32 i = 0; i < teamCount; i++) {
		BarTeamInfo* barInfo = (BarTeamInfo*)sBarTeamInfoList.ItemAt(i);
		if (barInfo->teams->HasItem((void*)(addr_t)team)) {
			if (_CacheTeamIcon(barInfo, size) != B_OK)
				return NULL;
			BBitmap* icon = barInfo->icon;

			// restore icon pointer back to setting
			if (size != fSettings.iconSize) {
				int32 index = (fSettings.iconSize - kMinimumIconSize)
					/ kIconSizeInterval;
				barInfo->icon = barInfo->iconCache[index];
			}

			if (icon == NULL)
				return NULL;

			BBitmap* copy = new(std::nothrow) BBitmap(icon);
			if (copy == NULL || copy->InitCheck() != B_OK) {
				delete copy;
				return NULL;
			}
			return copy;
		}
	}

	return NULL;
}


BBitmap*
TBarApp::FetchWindowIcon(bool local, bool minimized)
{
	int32 id = R_WindowShownIcon;
	int32 index = 0;

	if (local) {
		if (!minimized) {
			id = R_WindowShownIcon;
			index = 0;
		}
		else {
			id = R_WindowHiddenIcon;
			index = 1;
		}
	} else {
		if (!minimized) {
			id = R_WindowShownSwitchIcon;
			index = 2;
		}
		else {
			id = R_WindowHiddenSwitchIcon;
			index = 3;
		}
	}

	// create a new cache entry if not found
	WindowIconCache* winCache
		= (WindowIconCache*)sWindowIconCache.ItemAt(index);
	if (winCache == NULL)
		winCache = new WindowIconCache(id);

	_CacheWindowIcon(winCache);

	return winCache->icon;
}


void
TBarApp::AddTeam(team_id team, uint32 flags, const char* sig, entry_ref* ref)
{
	if ((flags & B_BACKGROUND_APP) != 0
		|| strcasecmp(sig, kDeskbarSignature) == 0) {
		// don't add if a background app or Deskbar itself
		return;
	}

	BAutolock autolock(sSubscriberLock);
	if (!autolock.IsLocked())
		return;

	// have we already seen this team, is this another instance of
	// a known app?
	BarTeamInfo* multiLaunchTeam = NULL;
	int32 teamCount = sBarTeamInfoList.CountItems();
	for (int32 i = 0; i < teamCount; i++) {
		BarTeamInfo* barInfo = (BarTeamInfo*)sBarTeamInfoList.ItemAt(i);
		if (barInfo->teams->HasItem((void*)(addr_t)team))
			return;
		if (strcasecmp(barInfo->sig, sig) == 0)
			multiLaunchTeam = barInfo;
	}

	if (multiLaunchTeam != NULL) {
		multiLaunchTeam->teams->AddItem((void*)(addr_t)team);

		int32 subsCount = sSubscribers.CountItems();
		if (subsCount > 0) {
			BMessage message(kAddTeam);
			message.AddInt32("team", team);
			message.AddString("sig", multiLaunchTeam->sig);

			for (int32 i = 0; i < subsCount; i++)
				((BMessenger*)sSubscribers.ItemAt(i))->SendMessage(&message);
		}
		return;
	}

	BString name;
	if (!gLocalizedNamePreferred
		|| BLocaleRoster::Default()->GetLocalizedFileName(name, *ref)
			!= B_OK) {
		name = ref->name;
	}

	BarTeamInfo* barInfo = new BarTeamInfo(new BList(), flags, strdup(sig),
		strdup(name.String()));
	_CacheTeamIcon(barInfo);
	barInfo->teams->AddItem((void*)(addr_t)team);
	sBarTeamInfoList.AddItem(barInfo);

	int32 subsCount = sSubscribers.CountItems();
	if (subsCount > 0) {
		for (int32 i = 0; i < subsCount; i++) {
			BMessenger* messenger = (BMessenger*)sSubscribers.ItemAt(i);
			BMessage message(B_SOME_APP_LAUNCHED);

			BList* tList = new BList(*(barInfo->teams));
			message.AddPointer("teams", tList);

			BBitmap* icon = new BBitmap(barInfo->icon);
			ASSERT(icon);

			message.AddPointer("icon", icon);

			message.AddInt32("flags", static_cast<int32>(barInfo->flags));
			message.AddString("name", barInfo->name);
			message.AddString("sig", barInfo->sig);

			messenger->SendMessage(&message);
		}
	}
}


void
TBarApp::RemoveTeam(team_id team)
{
	BAutolock autolock(sSubscriberLock);
	if (!autolock.IsLocked())
		return;

	int32 teamCount = sBarTeamInfoList.CountItems();
	for (int32 i = 0; i < teamCount; i++) {
		BarTeamInfo* barInfo = (BarTeamInfo*)sBarTeamInfoList.ItemAt(i);
		if (barInfo->teams->HasItem((void*)(addr_t)team)) {
			int32 subsCount = sSubscribers.CountItems();
			if (subsCount > 0) {
				BMessage message((barInfo->teams->CountItems() == 1)
					? B_SOME_APP_QUIT : kRemoveTeam);

				message.AddInt32("team", team);
				for (int32 i = 0; i < subsCount; i++) {
					BMessenger* messenger = (BMessenger*)sSubscribers.ItemAt(i);
					messenger->SendMessage(&message);
				}
			}

			barInfo->teams->RemoveItem((void*)(addr_t)team);
			if (barInfo->teams->CountItems() < 1) {
				delete (BarTeamInfo*)sBarTeamInfoList.RemoveItem(i);
				return;
			}
		}
	}
}


status_t
TBarApp::SetTeamIcon(team_id team, BBitmap* customIcon)
{
	if (customIcon == NULL)
		return B_BAD_VALUE;

	BAutolock autolock(sSubscriberLock);
	if (!autolock.IsLocked()) {
		delete customIcon;
		return B_ERROR;
	}

	BarTeamInfo* target = NULL;
	int32 teamCount = sBarTeamInfoList.CountItems();
	for (int32 i = 0; i < teamCount; i++) {
		BarTeamInfo* barInfo = (BarTeamInfo*)sBarTeamInfoList.ItemAt(i);
		if (barInfo->teams->HasItem((void*)(addr_t)team)) {
			target = barInfo;
			break;
		}
	}

	if (target == NULL) {
		delete customIcon;
		return B_ENTRY_NOT_FOUND;
	}

	delete target->customIcon;
	target->customIcon = customIcon;

	// Refresh already-cached sizes in place so borrowed pointers held by
	// subscribers (such as TTeamGroup in Switcher) stay valid.
	for (int32 i = 0; i < kIconCacheCount; i++) {
		if (target->iconCache[i] != NULL)
			ScaleBitmapRGBA32(target->customIcon, target->iconCache[i]);
	}
	_CacheTeamIcon(target);

	int32 subsCount = sSubscribers.CountItems();
	if (subsCount > 0) {
		BMessage message(kUpdateTeamIcon);
		message.AddInt32("team", team);
		message.AddString("sig", target->sig);

		for (int32 i = 0; i < subsCount; i++)
			((BMessenger*)sSubscribers.ItemAt(i))->SendMessage(&message);
	}

	return B_OK;
}


void
TBarApp::ResizeTeamIcons()
{
	BAutolock autolock(sSubscriberLock);
	if (!autolock.IsLocked())
		return;

	for (int32 i = sBarTeamInfoList.CountItems() - 1; i >= 0; i--) {
		BarTeamInfo* barInfo = (BarTeamInfo*)sBarTeamInfoList.ItemAt(i);
		if ((barInfo->flags & B_BACKGROUND_APP) == 0
			&& strcasecmp(barInfo->sig, kDeskbarSignature) != 0) {
			_CacheTeamIcon(barInfo);
		}
	}
}


int32
TBarApp::TeamIconSize()
{
	return be_control_look->ComposeIconSize(fSettings.iconSize).IntegerWidth()
		+ 1;
}


void
TBarApp::ShowPreferencesWindow()
{
	if (fPreferencesWindow == NULL) {
		fPreferencesWindow = new PreferencesWindow(BRect(100, 100, 320, 240));
		fPreferencesWindow->Show();
	} else if (fPreferencesWindow->Lock()) {
		if (fPreferencesWindow->IsHidden())
			fPreferencesWindow->Show();
		else
			fPreferencesWindow->Activate();

		fPreferencesWindow->Unlock();
	}
}


void
TBarApp::QuitPreferencesWindow()
{
	if (fPreferencesWindow == NULL)
		return;

	if (fPreferencesWindow->Lock()) {
		fPreferencesWindow->Quit();
			// Quit() destroys the window so don't unlock
		fPreferencesWindow = NULL;
	}
}


status_t
TBarApp::_CacheTeamIcon(BarTeamInfo* barInfo)
{
	if (barInfo == NULL)
		return B_BAD_VALUE;

	return _CacheTeamIcon(barInfo, fSettings.iconSize);
}


status_t
TBarApp::_CacheTeamIcon(BarTeamInfo* barInfo, int32 size)
{
	if (barInfo == NULL || size < kMinimumIconSize)
		return B_BAD_VALUE;

	// icon index based on the size in pixels, which follows the scale
	int32 composed = be_control_look->ComposeIconSize(size).IntegerWidth() + 1;
	// shortcut: sizes past kMaximumIconSize share the last slot (and leak the
	// bitmap they replace), fine until the cache holds scaled sizes
	const int32 index = std::min((composed - kMinimumIconSize)
		/ kIconSizeInterval, kIconCacheCount - 1);

	// first look in the icon cache
	barInfo->icon = barInfo->iconCache[index];
	if (barInfo->icon != NULL
		&& barInfo->icon->Bounds().IntegerWidth() + 1 == composed) {
		return B_OK;
	}
	BRect iconRect = BRect(0, 0, composed - 1, composed - 1);
	BBitmap* icon = new BBitmap(iconRect, B_RGBA32);

	if (barInfo->customIcon != NULL
		&& ScaleBitmapRGBA32(barInfo->customIcon, icon)) {
		barInfo->iconCache[index] = barInfo->icon = icon;
		return B_OK;
	}

	// icon wasn't in cache, get it from be_roster and cache it
	app_info appInfo;
	if (be_roster->GetAppInfo(barInfo->sig, &appInfo) == B_OK) {
		// fetch the app icon
		BFile file(&appInfo.ref, B_READ_ONLY);
		BAppFileInfo appMime(&file);
		if (appMime.GetIcon(icon, (icon_size)size) == B_OK) {
			barInfo->iconCache[index] = barInfo->icon = icon;

			return B_OK;
		}
	}

	// couldn't find the app icon
	// fetch the generic 3 boxes icon and cache it
	BMimeType defaultAppMime;
	defaultAppMime.SetTo(B_APP_MIME_TYPE);
	if (defaultAppMime.GetIcon(icon, (icon_size)size) == B_OK) {
		barInfo->iconCache[index] = barInfo->icon = icon;

		return B_OK;
	}

	// couldn't find generic 3 boxes icon
	// fill with transparent
	uint8* iconBits = (uint8*)icon->Bits();
	if (icon->ColorSpace() == B_RGBA32) {
		size_t i = 0;
		while (i < icon->BitsLength()) {
			iconBits[i++] = B_TRANSPARENT_32_BIT.red;
			iconBits[i++] = B_TRANSPARENT_32_BIT.green;
			iconBits[i++] = B_TRANSPARENT_32_BIT.blue;
			iconBits[i++] = B_TRANSPARENT_32_BIT.alpha;
		}
	} else {
		// Assume B_CMAP8
		for (size_t i = 0; i < icon->BitsLength(); i++)
			iconBits[i] = B_TRANSPARENT_MAGIC_CMAP8;
	}

	barInfo->iconCache[index] = barInfo->icon = icon;

	return B_OK;
}


status_t
TBarApp::_CacheWindowIcon(WindowIconCache* winCache)
{
	if (winCache == NULL)
		return B_BAD_VALUE;

	// icon index based on the icon size, clipped to the cache
	const BSize iconSize = be_control_look->ComposeIconSize(B_MINI_ICON);
	int32 pixels = iconSize.IntegerWidth() + 1;
	if (pixels < kMinimumFontSize)
		pixels = kMinimumFontSize;
	if (pixels > kMaximumFontSize)
		pixels = kMaximumFontSize;

	const int32 index = (pixels - kMinimumFontSize) / kFontSizeInterval;

	// first look in the icon cache
	winCache->icon = winCache->iconCache[index];
	if (winCache->icon != NULL)
		return B_OK;

	int32 id = winCache->id;
	uint8* data;
	size_t size;

	// icon wasn't in cache, get vector icon from resource and cache it
	data = (uint8*)AppResSet()->FindResource(B_VECTOR_ICON_TYPE, id, &size);
	if (data != NULL && size > 0) {
		// seems valid, scale bitmap according to the user interface scale
		BBitmap* icon = new(std::nothrow) BBitmap(BRect(B_ORIGIN, iconSize),
			B_RGBA32);
		if (icon != NULL && icon->InitCheck() == B_OK
			&& BIconUtils::GetVectorIcon(const_cast<const uint8*>(data),
				size, icon) == B_OK) {
			winCache->iconCache[index] = winCache->icon = icon;

			return B_OK;
		} else if (icon != NULL) {
			// ran out of memory allocating bitmap, this should never happen
			delete icon;
			delete winCache->iconCache[index];
			winCache->iconCache[index] = winCache->icon = NULL;

			return B_NO_MEMORY;
		}
	}

	return B_ERROR;
}


//	#pragma mark - BarTeamInfo


BarTeamInfo::BarTeamInfo(BList* teams, uint32 flags, char* sig, char* name,
	BBitmap* icon, BBitmap* customIcon)
	:
	teams(teams),
	flags(flags),
	sig(sig),
	name(name),
	icon(icon),
	customIcon(customIcon)
{
	_Init();
}


BarTeamInfo::BarTeamInfo(const BarTeamInfo &info)
	:
	teams(new BList(*info.teams)),
	flags(info.flags),
	sig(strdup(info.sig)),
	name(strdup(info.name)),
	icon(new BBitmap(*info.icon)),
	customIcon(NULL)
{
	_Init();
}


BarTeamInfo::~BarTeamInfo()
{
	delete teams;
	free(sig);
	free(name);
	delete customIcon;
	for (int32 i = 0; i < kIconCacheCount; i++)
		delete iconCache[i];
}


void
BarTeamInfo::_Init()
{
	for (int32 i = 0; i < kIconCacheCount; i++)
		iconCache[i] = NULL;
}


//	#pragma mark - WindowIconCache


WindowIconCache::WindowIconCache(int32 id, BBitmap* icon)
	:
	id(id),
	icon(icon)
{
	_Init();
}


WindowIconCache::WindowIconCache(const WindowIconCache &cache)
	:
	id(cache.id),
	icon(new BBitmap(*cache.icon))
{
	_Init();
}


WindowIconCache::~WindowIconCache()
{
	for (int32 i = 0; i < kWindowIconCacheCount; i++)
		delete iconCache[i];
}


void
WindowIconCache::_Init()
{
	for (int32 i = 0; i < kWindowIconCacheCount; i++)
		iconCache[i] = NULL;
}
