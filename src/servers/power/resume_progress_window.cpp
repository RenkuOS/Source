/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include "lid_monitor.h"
#include "resume_progress_window.h"
#include "sleep_policy.h"

#include <Screen.h>
#include <View.h>


static const bigtime_t kLooperLockTimeout = 200000;


class ResumeProgressView : public BView {
public:
	ResumeProgressView(BRect frame, int32 screenWidth, int32 screenHeight)
		:
		BView(frame, "resume_progress_view", B_FOLLOW_ALL_SIDES,
			B_WILL_DRAW),
		fScreenWidth(screenWidth),
		fScreenHeight(screenHeight),
		fPercent(0),
		fStage("Waking system")
	{
		SetViewColor(B_TRANSPARENT_COLOR);
	}

	void SetProgress(uint32 percent, const char* stage)
	{
		fPercent = percent > 100 ? 100 : percent;
		fStage = stage != NULL ? stage : "";
		Invalidate();
	}

	virtual void Draw(BRect /*updateRect*/)
	{
		BRect bounds = Bounds();
		rgb_color bg = { 24, 26, 32, 245 };
		rgb_color border = { 82, 92, 112, 255 };
		rgb_color textPrimary = { 242, 244, 248, 255 };
		rgb_color textSecondary = { 174, 182, 198, 255 };
		rgb_color track = { 54, 60, 72, 255 };
		rgb_color fill = { 74, 158, 255, 255 };

		SetHighColor(bg);
		FillRoundRect(bounds, 10, 10);
		SetHighColor(border);
		StrokeRoundRect(bounds.InsetByCopy(0.5f, 0.5f), 10, 10);

		ResumeProgressBarLayout layout = power_compute_resume_bar_layout(
			fScreenWidth, fScreenHeight, fPercent);
		if (!layout.valid)
			return;

		float padX = (float)layout.bar_x;
		float titleY = bounds.Height() * 0.34f;
		float stageY = bounds.Height() * 0.54f;

		SetLowColor(bg);
		SetHighColor(textPrimary);
		BFont titleFont(be_bold_font);
		titleFont.SetSize(fScreenWidth >= 2000 ? 17.0f : 14.0f);
		SetFont(&titleFont);
		DrawString("Resuming RenkuOS", BPoint(padX, titleY));

		SetHighColor(textSecondary);
		BFont stageFont(be_plain_font);
		stageFont.SetSize(fScreenWidth >= 2000 ? 13.0f : 11.0f);
		SetFont(&stageFont);
		DrawString(fStage.String(), BPoint(padX, stageY));

		BRect barRect((float)layout.bar_x, (float)layout.bar_y,
			(float)(layout.bar_x + layout.bar_width),
			(float)(layout.bar_y + layout.bar_height));
		SetHighColor(track);
		FillRoundRect(barRect, barRect.Height() / 2.0f,
			barRect.Height() / 2.0f);

		if (layout.fill_width > 0) {
			BRect fillRect(barRect.left, barRect.top,
				barRect.left + (float)layout.fill_width, barRect.bottom);
			SetHighColor(fill);
			FillRoundRect(fillRect, barRect.Height() / 2.0f,
				barRect.Height() / 2.0f);
		}
	}

private:
	int32	fScreenWidth;
	int32	fScreenHeight;
	uint32	fPercent;
	BString	fStage;
};


ResumeProgressWindow::ResumeProgressWindow(BRect frame, int32 screenWidth,
	int32 screenHeight)
	:
	BWindow(frame, "Resuming", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL,
		B_NOT_MOVABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_RESIZABLE
			| B_AVOID_FOCUS),
	fView(NULL),
	fScreenWidth(screenWidth),
	fScreenHeight(screenHeight)
{
	fView = new ResumeProgressView(Bounds(), screenWidth, screenHeight);
	AddChild(fView);
}


ResumeProgressWindow*
ResumeProgressWindow::ShowOverlay()
{
	if (!power_ensure_gui_context())
		return NULL;

	BScreen screen(B_MAIN_SCREEN_ID);
	if (!screen.IsValid())
		return NULL;

	BRect screenFrame = screen.Frame();
	int32 width = (int32)screenFrame.IntegerWidth() + 1;
	int32 height = (int32)screenFrame.IntegerHeight() + 1;
	ResumeProgressBarLayout layout = power_compute_resume_bar_layout(width,
		height, 10);
	if (!layout.valid)
		return NULL;

	BRect frame((float)layout.window_x, (float)layout.window_y,
		(float)(layout.window_x + layout.window_width - 1),
		(float)(layout.window_y + layout.window_height - 1));
	ResumeProgressWindow* window = new ResumeProgressWindow(frame, width,
		height);
	window->Show();
	return window;
}


void
ResumeProgressWindow::UpdateProgress(uint32 percent, const char* stage)
{
	if (LockWithTimeout(kLooperLockTimeout) != B_OK)
		return;
	if (fView != NULL) {
		fView->SetProgress(percent, stage);
		fView->Sync();
	}
	Unlock();
}


void
ResumeProgressWindow::Dismiss()
{
	if (LockWithTimeout(kLooperLockTimeout) == B_OK) {
		Quit();
		return;
	}
	PostMessage(B_QUIT_REQUESTED);
}
