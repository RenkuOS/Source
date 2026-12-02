/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


#include "BreadcrumbBar.h"

#include <Font.h>
#include <Message.h>
#include <Window.h>

#include <stdio.h>
#include <string.h>

#include "Commands.h"
#include "Navigator.h"


namespace BPrivate {


static const float kSegmentHPadding = 8.0f;
static const float kSeparatorWidth = 14.0f;
static const float kBarHeight = 24.0f;


BBreadcrumbBar::BBreadcrumbBar()
	:
	BView("BreadcrumbBar", B_WILL_DRAW | B_FULL_UPDATE_ON_RESIZE),
	fSegments(NULL),
	fSegmentCount(0),
	fSegmentCapacity(0),
	fLayoutDirty(true)
{
	SetViewColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	SetLowColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	SetExplicitMinSize(BSize(B_SIZE_UNSET, kBarHeight));
	SetExplicitPreferredSize(BSize(B_SIZE_UNLIMITED, kBarHeight));
	SetExplicitMaxSize(BSize(B_SIZE_UNLIMITED, kBarHeight));
}


BBreadcrumbBar::~BBreadcrumbBar()
{
	delete[] fSegments;
}


void
BBreadcrumbBar::AttachedToWindow()
{
	BView::AttachedToWindow();
	SetFont(be_plain_font);
}


BSize
BBreadcrumbBar::MinSize()
{
	return BSize(40.0f, kBarHeight);
}


BSize
BBreadcrumbBar::PreferredSize()
{
	return BSize(B_SIZE_UNLIMITED, kBarHeight);
}


void
BBreadcrumbBar::SetPath(const char* path)
{
	if (path == NULL)
		path = "";
	if (fPath == path)
		return;

	fPath = path;
	_Rebuild();
	Invalidate();
}


void
BBreadcrumbBar::ResizeTo(float width, float height)
{
	BView::ResizeTo(width, height);
	fLayoutDirty = true;
}


void
BBreadcrumbBar::_Rebuild()
{
	delete[] fSegments;
	fSegments = NULL;
	fSegmentCount = 0;
	fSegmentCapacity = 0;

	if (fPath.IsEmpty())
		return;

	// count components: "/" alone has none (root shows as volume name
	// only); "/a/b" has two
	int32 count = 0;
	for (const char* p = fPath.String(); *p != '\0'; p++) {
		if (*p == '/' && p[1] != '\0' && p[1] != '/')
			count++;
	}
	if (count == 0)
		count = 1; // root itself

	fSegments = new(std::nothrow) Segment[count];
	if (fSegments == NULL)
		return;
	fSegmentCapacity = count;

	BString current;
	const char* p = fPath.String();

	if (strcmp(p, "/") == 0) {
		fSegments[0].label = "/";
		fSegments[0].path = "/";
		fSegmentCount = 1;
		fLayoutDirty = true;
		return;
	}

	while (*p != '\0' && fSegmentCount < fSegmentCapacity) {
		if (*p == '/') {
			p++;
			continue;
		}
		const char* start = p;
		while (*p != '\0' && *p != '/')
			p++;

		BString component;
		component.Append(start, p - start);
		current += "/";
		current += component;

		Segment& segment = fSegments[fSegmentCount++];
		segment.label = component;
		segment.path = current;
	}
	fLayoutDirty = true;
}


void
BBreadcrumbBar::Draw(BRect updateRect)
{
	BRect bounds = Bounds();
	SetLowColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	FillRect(updateRect, B_SOLID_LOW);

	if (fSegmentCount == 0)
		return;

	BFont font;
	GetFont(&font);
	font_height fh;
	font.GetHeight(&fh);
	float baseline = (bounds.Height() + fh.ascent - fh.descent) / 2.0f;

	float x = 4.0f;
	rgb_color textColor = ui_color(B_PANEL_TEXT_COLOR);
	rgb_color separatorColor = textColor;
	separatorColor.alpha = 110;

	for (int32 i = 0; i < fSegmentCount; i++) {
		Segment& segment = fSegments[i];

		SetHighColor(textColor);
		float labelWidth = font.StringWidth(segment.label.String());
		DrawString(segment.label.String(), BPoint(x + kSegmentHPadding / 2,
			baseline));

		float segmentWidth = labelWidth + kSegmentHPadding;
		segment.frame = BRect(x, 0, x + segmentWidth, bounds.bottom);
		x += segmentWidth;

		// chevron separator between segments
		if (i < fSegmentCount - 1) {
			SetHighColor(separatorColor);
			float cy = bounds.Height() / 2.0f;
			float cx = x + kSeparatorWidth / 2.0f;
			StrokeLine(BPoint(cx - 2.0f, cy - 5.0f), BPoint(cx + 2.0f, cy));
			StrokeLine(BPoint(cx + 2.0f, cy), BPoint(cx - 2.0f, cy + 5.0f));
			x += kSeparatorWidth;
		}
	}
	fLayoutDirty = false;
}


int32
BBreadcrumbBar::_HitTest(BPoint where) const
{
	for (int32 i = 0; i < fSegmentCount; i++) {
		if (fSegments[i].frame.Contains(where))
			return i;
	}
	return -1;
}


void
BBreadcrumbBar::MouseDown(BPoint where)
{
	int32 index = _HitTest(where);
	if (index < 0 || Window() == NULL) {
		BView::MouseDown(where);
		return;
	}

	// navigate the window to the segment's path, same mechanism as the
	// sidebar and the navigator toolbar
	entry_ref ref;
	if (get_ref_for_path(fSegments[index].path.String(), &ref) == B_OK) {
		BMessage message(kSwitchDirectory);
		message.AddRef("refs", &ref);
		message.AddInt32("action", kActionSet);
		Window()->PostMessage(&message);
	}
}


} // namespace BPrivate
