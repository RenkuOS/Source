/*
 * Copyright 2008 Karsten Heimrich, host.haiku@gmx.de. All rights reserved.
 * Distributed under the terms of the MIT License.
 */


#include "CalendarMenuWindow.h"

#include <Button.h>
#include <CalendarView.h>
#include <GridLayoutBuilder.h>
#include <GroupLayout.h>
#include <GroupLayoutBuilder.h>
#include <GroupView.h>
#include <Locale.h>
#include <Screen.h>
#include <SpaceLayoutItem.h>
#include <String.h>
#include <StringView.h>

#include <algorithm>
#include <math.h>


using BPrivate::BCalendarView;

enum {
	kInvokationMessage,
	kMonthDownMessage,
	kMonthUpMessage,
	kYearDownMessage,
	kYearUpMessage
};


//	#pragma mark - FlatButton


class FlatButton : public BButton {
public:
					FlatButton(const BString& label, uint32 what)
						: BButton(label.String(), new BMessage(what)) {}
	virtual			~FlatButton() {}

	virtual void	Draw(BRect updateRect);
};


void
FlatButton::Draw(BRect updateRect)
{
	updateRect = Bounds();
	rgb_color highColor = HighColor();

	SetHighColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	FillRect(updateRect);

	font_height fh;
	GetFontHeight(&fh);

	const char* label = Label();
	const float stringWidth = StringWidth(label);
	const float x = (updateRect.right - stringWidth) / 2.0f;
	const float labelY = updateRect.top
		+ ((updateRect.Height() - fh.ascent - fh.descent) / 2.0f)
		+ fh.ascent + 1.0f;

	SetHighColor(highColor);
	DrawString(label, BPoint(x, labelY));

	if (IsFocus()) {
		SetHighColor(ui_color(B_KEYBOARD_NAVIGATION_COLOR));
		StrokeRect(updateRect);
	}
}


//	#pragma mark - CalendarMenuWindow


CalendarMenuWindow::CalendarMenuWindow(BPoint where)
	:
	BWindow(BRect(0.0, 0.0, 100.0, 130.0), "", B_BORDERED_WINDOW,
		B_AUTO_UPDATE_SIZE_LIMITS | B_ASYNCHRONOUS_CONTROLS | B_CLOSE_ON_ESCAPE
			| B_NOT_MINIMIZABLE | B_NOT_MOVABLE | B_NOT_RESIZABLE
			| B_NOT_ZOOMABLE),
	fYearLabel(NULL),
	fMonthLabel(NULL),
	fCalendarView(NULL),
	fGridLayout(NULL),
	fAnchorRight(false),
	fAnchorBottom(false),
	fSuppressFirstClose(true)
{
	SetFeel(B_FLOATING_ALL_WINDOW_FEEL);

	RemoveShortcut('H', B_COMMAND_KEY | B_CONTROL_KEY);
	AddShortcut('W', B_COMMAND_KEY, new BMessage(B_QUIT_REQUESTED));

	fYearLabel = new BStringView("year", "");
	fMonthLabel = new BStringView("month", "");

	fCalendarView = new BCalendarView(Bounds(), "calendar", B_FOLLOW_ALL);
	fCalendarView->SetInvocationMessage(new BMessage(kInvokationMessage));

	BGroupLayout* layout = new BGroupLayout(B_HORIZONTAL);
	SetLayout(layout);

	// the insets and spacing grow with the scale, the layouts take changes
	// of it themselves
	const float spacing = 5.0f * ui_scale();

	fGridLayout = BGridLayoutBuilder(spacing)
		.Add(new FlatButton("-", kMonthDownMessage), 0, 0)
		.Add(fMonthLabel, 1, 0)
		.Add(new FlatButton("+", kMonthUpMessage), 2, 0)
		.Add(BSpaceLayoutItem::CreateGlue(), 3, 0)
		.Add(new FlatButton("-", kYearDownMessage), 4, 0)
		.Add(fYearLabel, 5, 0)
		.Add(new FlatButton("+", kYearUpMessage), 6, 0)
		.SetInsets(spacing, 0.0, spacing, 0.0);
	_UpdateMinSizes();

	BGroupView* groupView = new BGroupView(B_VERTICAL, 2 * spacing);
	BView* view = BGroupLayoutBuilder(B_VERTICAL, spacing)
		.Add(fGridLayout->View())
		.Add(fCalendarView)
		.SetInsets(spacing, spacing, spacing, spacing)
		.TopView();
	groupView->AddChild(view);
	AddChild(groupView);

	MoveTo(where);
	_UpdateDate(BDate::CurrentDate(B_LOCAL_TIME));
}


CalendarMenuWindow::~CalendarMenuWindow()
{
}


void
CalendarMenuWindow::Show()
{
	BRect screen(BScreen().Frame());

	float right = screen.right;
	float bottom = screen.bottom;

	BRect rightTop(right / 2.0, screen.top, right, bottom / 2.0);
	BRect rightBottom(right / 2.0, bottom / 2.0, right + 1.0, bottom + 1.0);
	BRect leftBottom(screen.left, bottom / 2.0, right / 2.0, bottom + 1.0);

	BPoint where = Frame().LeftTop();
	BSize size = GetLayout()->PreferredSize();

	fAnchorRight = rightTop.Contains(where) || rightBottom.Contains(where);
	fAnchorBottom = leftBottom.Contains(where) || rightBottom.Contains(where);
	if (fAnchorRight)
		where.x -= size.width;
	if (fAnchorBottom)
		where.y -= (size.height + 4.0 * ui_scale());

	// the corner next to the clock
	fAnchor.x = fAnchorRight ? where.x + size.width : where.x;
	fAnchor.y = fAnchorBottom ? where.y + size.height : where.y;

	MoveTo(where);
	fCalendarView->MakeFocus(true);

	BWindow::Show();
}


void
CalendarMenuWindow::WindowActivated(bool active)
{
	if (active)
		return;

	if (mouse_mode() != B_FOCUS_FOLLOWS_MOUSE) {
		if (!active)
			PostMessage(B_QUIT_REQUESTED);
	} else {
		if (fSuppressFirstClose && !active) {
			fSuppressFirstClose = false;
			return;
		}

		if (!fSuppressFirstClose && !active)
			PostMessage(B_QUIT_REQUESTED);
	}
}


void
CalendarMenuWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kInvokationMessage:
		{
			int32 day, month, year;
			message->FindInt32("day", &day);
			message->FindInt32("month", &month);
			message->FindInt32("year", &year);

			_UpdateDate(BDate(year, month, day));
			break;
		}

		case kMonthDownMessage:
		case kMonthUpMessage:
		{
			BDate date = fCalendarView->Date();
			date.AddMonths(kMonthDownMessage == message->what ? -1 : 1);
			_UpdateDate(date);
			break;
		}

		case kYearDownMessage:
		case kYearUpMessage:
		{
			BDate date = fCalendarView->Date();
			date.AddYears(kYearDownMessage == message->what ? -1 : 1);
			_UpdateDate(date);
			break;
		}

		case B_FONTS_UPDATED:
		{
			float ratio;
			if (message->FindFloat("be:ui scale ratio", &ratio) == B_OK)
				_Rescale(ratio);
			BWindow::MessageReceived(message);
			break;
		}

		default:
			BWindow::MessageReceived(message);
			break;
	}
}


/*!	The window has a border only, so it isn't resized with the scale like
	titled windows are. It takes its new preferred size and keeps its place
	next to the clock: the distance of its corner there from the screen edges
	changes with the scale, as the Deskbar's does.
*/
void
CalendarMenuWindow::_Rescale(float ratio)
{
	_UpdateMinSizes();
	UpdateSizeLimits();

	BRect screen = BScreen(this).Frame();
	fAnchor.x = fAnchorRight
		? screen.right - (screen.right - fAnchor.x) * ratio
		: screen.left + (fAnchor.x - screen.left) * ratio;
	fAnchor.y = fAnchorBottom
		? screen.bottom - (screen.bottom - fAnchor.y) * ratio
		: screen.top + (fAnchor.y - screen.top) * ratio;

	BSize size = GetLayout()->PreferredSize();
	ResizeTo(size.width, size.height);

	BPoint where = fAnchor;
	if (fAnchorRight)
		where.x -= size.width;
	if (fAnchorBottom)
		where.y -= size.height;

	where.x = std::max(screen.left,
		std::min(where.x, screen.right - size.width));
	where.y = std::max(screen.top,
		std::min(where.y, screen.bottom - size.height));
	MoveTo(roundf(where.x), roundf(where.y));
}


void
CalendarMenuWindow::_UpdateMinSizes()
{
	float width, height;
	fMonthLabel->GetPreferredSize(&width, &height);

	for (int32 i = 0; i < fGridLayout->CountItems(); i++) {
		FlatButton* button = dynamic_cast<FlatButton*>(
			fGridLayout->BLayout::ItemAt(i)->View());
		if (button != NULL)
			button->SetExplicitMinSize(BSize(height, height));
	}

	fGridLayout->SetMinColumnWidth(1, be_plain_font->StringWidth("September"));
}


void
CalendarMenuWindow::_UpdateDate(const BDate& date)
{
	if (!date.IsValid())
		return;

	fCalendarView->SetDate(date);

	BString text;
	text << date.Year();
	fYearLabel->SetText(text.String());

	fMonthLabel->SetText(date.LongMonthName(date.Month()).String());
}
