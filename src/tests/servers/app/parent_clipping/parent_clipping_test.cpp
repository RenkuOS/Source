/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file parent_clipping_test.cpp
	\brief Tests that a view draws only inside of its parent.

	In each case, a view reaches out of its parent, and a child hides a part of
	it. Everything outside of the parent must stay white on the screen.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <stdio.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>


static const int32 kSize = 120;
static const uint32 kWhite = 0xffffff, kRed = 0xff0000, kBlue = 0x0000ff;
static const BRect kParent(40, 40, 79, 79);

static const struct {
	const char*	name;
	BRect		view;		// in the window
	BRect		child;		// in the view
} kCases[] = {
	{ "out on the right, no child", BRect(50, 50, 99, 69), BRect() },
	{ "out on the right, child there", BRect(50, 50, 99, 69),
		BRect(35, 0, 49, 19) },
	{ "out on the left, child there", BRect(20, 50, 69, 69),
		BRect(0, 0, 9, 19) },
	{ "out on the left, child on the right", BRect(20, 50, 69, 69),
		BRect(25, 0, 49, 19) },
	{ "out at the top, child at the bottom", BRect(50, 20, 69, 69),
		BRect(0, 25, 19, 49) },
	{ "out at the bottom, child at the top", BRect(50, 50, 69, 99),
		BRect(0, 0, 19, 24) },
	{ "out on all sides, child in the middle", BRect(20, 20, 99, 99),
		BRect(30, 30, 49, 49) },
	{ "completely outside", BRect(90, 50, 109, 69), BRect(0, 0, 9, 9) },
	{ "completely inside", BRect(45, 45, 74, 74), BRect(5, 5, 9, 9) }
};


//!	Fills itself, and more.
class ColorView : public BView {
public:
	ColorView(BRect frame, uint8 red, uint8 green, uint8 blue)
		:
		BView(frame, "color", B_FOLLOW_NONE, B_WILL_DRAW)
	{
		SetViewColor(B_TRANSPARENT_COLOR);
		SetHighColor(red, green, blue);
	}

	virtual void Draw(BRect)
	{
		FillRect(Bounds().InsetByCopy(-kSize, -kSize));
	}
};


static bool
read_screen(BBitmap& bitmap, BRect frame)
{
	snooze(200000);
	return BScreen().ReadBitmap(&bitmap, false, &frame) == B_OK;
}


int
main()
{
	alarm(60);
	BApplication app("application/x-vnd.RenkuOS-parent_clipping_test");

	const BRect frame(100, 100, 99 + kSize, 99 + kSize);
	BWindow* window = new BWindow(frame, "parent clipping",
		B_NO_BORDER_WINDOW_LOOK, B_FLOATING_ALL_WINDOW_FEEL, B_AVOID_FOCUS);
	BView* background = new ColorView(frame.OffsetToCopy(B_ORIGIN), 255, 255,
		255);
	window->AddChild(background);
	window->Show();

	int failures = 0;
	const int count = sizeof(kCases) / sizeof(kCases[0]);
	BBitmap screen(frame.OffsetToCopy(B_ORIGIN), B_RGB32);
	for (int i = 0; i < count; i++) {
		const BRect visible = kCases[i].view & kParent;
		const BRect child = kCases[i].child.OffsetByCopy(
			kCases[i].view.LeftTop());

		window->Lock();
		BView* parent = new ColorView(kParent, 255, 255, 255);
		BView* view = new ColorView(
			kCases[i].view.OffsetByCopy(-kParent.left, -kParent.top), 255, 0, 0);
		if (kCases[i].child.IsValid())
			view->AddChild(new ColorView(kCases[i].child, 0, 0, 255));
		parent->AddChild(view);
		background->AddChild(parent);
		window->UpdateIfNeeded();
		window->Sync();
		window->Unlock();

		if (!read_screen(screen, frame)
			|| (*(const uint32*)screen.Bits() & 0xffffff) != kWhite) {
			printf("CANNOT RUN: the window can't be seen\n");
			_exit(2);
		}

		int outside = 0;
		int inside = 0;
		for (int32 y = 0; y < kSize; y++) {
			const uint32* row = (const uint32*)((const uint8*)screen.Bits()
				+ y * screen.BytesPerRow());
			for (int32 x = 0; x < kSize; x++) {
				const BPoint where(x, y);
				uint32 expected = kWhite;
				if (visible.Contains(where)) {
					expected = kCases[i].child.IsValid() && child.Contains(where)
						? kBlue : kRed;
				}
				if ((row[x] & 0xffffff) != expected) {
					if (kParent.Contains(where))
						inside++;
					else
						outside++;
				}
			}
		}
		printf("%s: %d pixels wrong outside of the parent, %d inside\n",
			kCases[i].name, outside, inside);
		if (outside + inside > 0)
			failures++;

		window->Lock();
		parent->RemoveSelf();
		delete parent;
		window->Unlock();
	}

	printf("%s: %d of %d cases failed\n", failures == 0 ? "PASS" : "FAIL",
		failures, count);
	fflush(stdout);
	_exit(failures == 0 ? 0 : 1);
}
