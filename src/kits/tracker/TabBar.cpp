/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


#include "TabBar.h"

#include <Font.h>
#include <Message.h>
#include <Window.h>


namespace BPrivate {


static const float kTabBarHeight = 26.0f;
static const float kTabFloorWidth = 16.0f;
static const float kTabCloseBoxMinWidth = 56.0f;
static const float kTabMaxWidth = 180.0f;
static const float kTabHPadding = 10.0f;
static const float kCloseBoxSize = 12.0f;
static const float kPlusSize = 20.0f;
static const float kTabSpacing = 2.0f;


BTabBar::BTabBar()
	:
	BView("TabBar", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE),
	fTabs(NULL),
	fTabCount(0),
	fTabCapacity(0),
	fCurrent(-1),
	fTabsEnabled(true)
{
	SetViewColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	SetLowColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	SetExplicitMinSize(BSize(B_SIZE_UNSET, kTabBarHeight));
	SetExplicitPreferredSize(BSize(B_SIZE_UNLIMITED, kTabBarHeight));
	SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, kTabBarHeight));
	Hide();
}


BTabBar::~BTabBar()
{
	delete[] fTabs;
}


void
BTabBar::AttachedToWindow()
{
	BView::AttachedToWindow();
	SetFont(be_plain_font);
}


BSize
BTabBar::MinSize()
{
	return BSize(80.0f, kTabBarHeight);
}


BSize
BTabBar::PreferredSize()
{
	return BSize(B_SIZE_UNLIMITED, kTabBarHeight);
}


BSize
BTabBar::MaxSize()
{
	return BSize(B_SIZE_UNLIMITED, kTabBarHeight);
}


void
BTabBar::_EnsureCapacity(int32 count)
{
	if (count <= fTabCapacity)
		return;

	int32 newCapacity = count + 4;
	Tab* newTabs = new(std::nothrow) Tab[newCapacity];
	if (newTabs == NULL)
		return;

	for (int32 i = 0; i < fTabCount; i++)
		newTabs[i] = fTabs[i];

	delete[] fTabs;
	fTabs = newTabs;
	fTabCapacity = newCapacity;
}


void
BTabBar::AddTab(const char* title)
{
	_EnsureCapacity(fTabCount + 1);
	if (fTabCount >= fTabCapacity)
		return;

	fTabs[fTabCount].title = title != NULL ? title : "";
	fTabCount++;
	_UpdateVisibility();
	Invalidate();
}


void
BTabBar::RemoveTab(int32 index)
{
	if (index < 0 || index >= fTabCount)
		return;

	for (int32 i = index; i < fTabCount - 1; i++)
		fTabs[i] = fTabs[i + 1];
	fTabCount--;

	if (fCurrent >= fTabCount)
		fCurrent = fTabCount - 1;
	_UpdateVisibility();
	Invalidate();
}


void
BTabBar::RemoveAllTabs()
{
	fTabCount = 0;
	fCurrent = -1;
	_UpdateVisibility();
	Invalidate();
}


void
BTabBar::_UpdateVisibility()
{
	// macOS Finder behavior: the tab bar only appears once more than
	// one tab is open; with a single tab it stays hidden
	if (fTabsEnabled && fTabCount > 1 && IsHidden())
		Show();
	else if ((!fTabsEnabled || fTabCount <= 1) && !IsHidden())
		Hide();
}


void
BTabBar::SetTabsEnabled(bool enabled)
{
	if (fTabsEnabled == enabled)
		return;

	fTabsEnabled = enabled;
	_UpdateVisibility();
}


void
BTabBar::SetTabTitle(int32 index, const char* title)
{
	if (index < 0 || index >= fTabCount)
		return;
	fTabs[index].title = title != NULL ? title : "";
	Invalidate();
}


void
BTabBar::SetCurrentTab(int32 index)
{
	if (index == fCurrent)
		return;
	fCurrent = index;
	Invalidate();
}


// layout the tab frames across the available width; every visible tab
// gets an equal share clamped to [kTabFloorWidth, kTabMaxWidth]. fitting
// every tab and the new-tab button inside the bar always wins over a
// minimum width: an unreachable tab is worse than a narrow one
void
BTabBar::_Layout()
{
	float width = Bounds().Width();
	float x = 4.0f;
	float plusReserve = kPlusSize + 8.0f;
	float available = width - x - plusReserve - 4.0f;

	float tabWidth = kTabMaxWidth;
	if (fTabCount > 0) {
		float totalSpacing = kTabSpacing * (fTabCount - 1);
		tabWidth = (available - totalSpacing) / fTabCount;
		if (tabWidth > kTabMaxWidth)
			tabWidth = kTabMaxWidth;
		if (tabWidth < kTabFloorWidth)
			tabWidth = kTabFloorWidth;
	}

	float height = Bounds().Height();
	for (int32 i = 0; i < fTabCount; i++) {
		fTabs[i].frame = BRect(x, 2.0f, x + tabWidth, height - 2.0f);
		// the active tab keeps its close box down to the smallest width
		// the box fits at all: with many tabs open, closing must stay
		// possible somehow, and activating a tab is always one click
		bool hasCloseBox = tabWidth >= kTabCloseBoxMinWidth
			|| (i == fCurrent && tabWidth >= kCloseBoxSize + 8.0f);
		if (hasCloseBox) {
			fTabs[i].closeFrame = BRect(
				x + tabWidth - kCloseBoxSize - 4.0f,
				(height - kCloseBoxSize) / 2.0f,
				x + tabWidth - 4.0f, (height + kCloseBoxSize) / 2.0f);
		} else {
			// too narrow for a usable close box; an invalid frame can
			// never be hit and the box is not drawn. note: the plain
			// BRect() constructor leaves the coordinates uninitialized
			fTabs[i].closeFrame = BRect(0, 0, -1, -1);
		}
		x += tabWidth + kTabSpacing;
	}

	// pin the new-tab button inside the visible area even if rounding
	// or the width floor pushed the tabs past the reserved space
	float plusLeft = x + 2.0f;
	float plusMaxLeft = width - kPlusSize - 4.0f;
	if (plusLeft > plusMaxLeft)
		plusLeft = plusMaxLeft;
	fPlusFrame = BRect(plusLeft, (height - kPlusSize) / 2.0f,
		plusLeft + kPlusSize, (height + kPlusSize) / 2.0f);
}


int32
BTabBar::_HitTestTab(BPoint where, bool* hitClose, bool* hitPlus) const
{
	if (hitClose != NULL)
		*hitClose = false;
	if (hitPlus != NULL)
		*hitPlus = false;

	if (fPlusFrame.Contains(where)) {
		if (hitPlus != NULL)
			*hitPlus = true;
		return -1;
	}

	for (int32 i = 0; i < fTabCount; i++) {
		if (fTabs[i].frame.Contains(where)) {
			if (hitClose != NULL && fTabs[i].closeFrame.Contains(where))
				*hitClose = true;
			return i;
		}
	}
	return -1;
}


void
BTabBar::Draw(BRect updateRect)
{
	_Layout();

	rgb_color panelColor = ui_color(B_PANEL_BACKGROUND_COLOR);
	SetLowColor(panelColor);
	FillRect(updateRect, B_SOLID_LOW);

	BFont font;
	GetFont(&font);
	font_height fh;
	font.GetHeight(&fh);

	rgb_color activeColor = ui_color(B_LIST_BACKGROUND_COLOR);
	rgb_color inactiveColor = tint_color(panelColor, B_DARKEN_1_TINT);
	rgb_color textColor = ui_color(B_PANEL_TEXT_COLOR);
	rgb_color borderColor = tint_color(panelColor, B_DARKEN_2_TINT);

	for (int32 i = 0; i < fTabCount; i++) {
		bool active = (i == fCurrent);
		BRect frame = fTabs[i].frame;

		SetLowColor(active ? activeColor : inactiveColor);
		FillRect(frame, B_SOLID_LOW);

		SetHighColor(borderColor);
		StrokeRect(frame);

		// label, truncated to fit with the close box reserving space
		float baseline = frame.top
			+ (frame.Height() + fh.ascent - fh.descent) / 2.0f;
		SetHighColor(textColor);
		BString label(fTabs[i].title);
		float maxWidth = frame.Width() - 2.0f * kTabHPadding;
		if (fTabCount > 1 && fTabs[i].closeFrame.IsValid())
			maxWidth -= kCloseBoxSize;
		if (maxWidth > 0) {
			TruncateString(&label, B_TRUNCATE_END, maxWidth);
			DrawString(label.String(),
				BPoint(frame.left + kTabHPadding, baseline));
		}
		// when even the padding does not fit, nothing is drawn: an empty
		// tab beats a label bleeding over its neighbours

		// close button (x), only drawn when there is more than one tab
		// and the tab is wide enough for it
		if (fTabCount > 1 && fTabs[i].closeFrame.IsValid()) {
			BRect close = fTabs[i].closeFrame;
			float inset = 2.5f;
			SetHighColor(textColor);
			StrokeLine(
				BPoint(close.left + inset, close.top + inset),
				BPoint(close.right - inset, close.bottom - inset));
			StrokeLine(
				BPoint(close.right - inset, close.top + inset),
				BPoint(close.left + inset, close.bottom - inset));
		}
	}

	// the "+" new-tab button
	SetLowColor(inactiveColor);
	FillRect(fPlusFrame, B_SOLID_LOW);
	SetHighColor(borderColor);
	StrokeRect(fPlusFrame);
	SetHighColor(textColor);
	float cx = (fPlusFrame.left + fPlusFrame.right) / 2.0f;
	float cy = (fPlusFrame.top + fPlusFrame.bottom) / 2.0f;
	float arm = 4.0f;
	StrokeLine(BPoint(cx - arm, cy), BPoint(cx + arm, cy));
	StrokeLine(BPoint(cx, cy - arm), BPoint(cx, cy + arm));
}


void
BTabBar::MouseDown(BPoint where)
{
	if (Window() == NULL) {
		BView::MouseDown(where);
		return;
	}

	_Layout();

	bool hitClose = false;
	bool hitPlus = false;
	int32 index = _HitTestTab(where, &hitClose, &hitPlus);

	if (hitPlus) {
		BMessage message(kMsgTabNewRequested);
		Window()->PostMessage(&message, this);
		return;
	}

	if (index >= 0) {
		if (hitClose) {
			BMessage message(kMsgTabCloseRequested);
			message.AddInt32("index", index);
			Window()->PostMessage(&message, this);
		} else if (index != fCurrent) {
			BMessage message(kMsgTabSelected);
			message.AddInt32("index", index);
			Window()->PostMessage(&message, this);
		}
		return;
	}

	BView::MouseDown(where);
}


} // namespace BPrivate
