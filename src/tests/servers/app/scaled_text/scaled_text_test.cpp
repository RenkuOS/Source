/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


/*!	\file scaled_text_test.cpp
	\brief Tests text in a view that gets its scale when it is attached.

	The state of a view is sent to app_server when the view is attached, and
	read back when it is removed. In both cases, the font must fit the scale:
	text has to look the same as in a view that was scaled while attached.

	Everything is drawn into bitmaps, nothing appears on screen. A bad
	app_server only draws text with the wrong size.

	Exit code: 0 passed, 1 failed, 2 the test could not run.
*/


#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <Font.h>
#include <View.h>

#include <ViewPrivate.h>


static const BRect kBounds(0, 0, 299, 149);
static const uint8 kBackground = 0x40;
static const float kFontSize = 12;

static int sFailures;


static void
timed_out(int)
{
	static const char kMessage[] = "FAIL: not done within 30 s\n";
	write(STDOUT_FILENO, kMessage, sizeof(kMessage) - 1);
	_exit(1);
}


static void
cannot_run(const char* reason)
{
	printf("CANNOT RUN: %s\n", reason);
	fflush(stdout);
	_exit(2);
}


static void
report(const char* name, bool ok)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", name);
	fflush(stdout);
	if (!ok)
		sFailures++;
}


//!	A locked bitmap to draw into.
class Canvas {
public:
	Canvas()
		:
		fBitmap(kBounds, B_RGB32, true)
	{
		if (fBitmap.InitCheck() != B_OK || !fBitmap.Lock())
			cannot_run("cannot create a bitmap");
	}

	~Canvas()
	{
		fBitmap.Unlock();
	}

	void Add(BView* view)
	{
		fBitmap.AddChild(view);
	}

	//!	Draws the text and a line below it, and nothing else.
	void Draw(BView* view)
	{
		view->Sync();
		memset(fBitmap.Bits(), kBackground, fBitmap.BitsLength());
		view->DrawString("Ag", BPoint(5, 20));
		view->StrokeLine(BPoint(5, 25), BPoint(30, 25));
		view->Sync();
	}

	bool IsEmpty() const
	{
		const uint8* bits = (const uint8*)fBitmap.Bits();
		for (size_t i = 0; i < fBitmap.BitsLength(); i++) {
			if (bits[i] != kBackground)
				return false;
		}
		return true;
	}

	bool operator==(const Canvas& other) const
	{
		return memcmp(fBitmap.Bits(), other.fBitmap.Bits(),
			fBitmap.BitsLength()) == 0;
	}

private:
	BBitmap	fBitmap;
};


static BView*
create_view()
{
	BView* view = new BView(kBounds, "canvas", B_FOLLOW_NONE, B_WILL_DRAW);
	view->SetViewColor(B_TRANSPARENT_COLOR);
	view->SetFontSize(kFontSize);
	return view;
}


//!	The font size app_server answers with.
static float
server_font_size(BView* view)
{
	BView::Private(view).ForgetState();
	BFont font;
	view->GetFont(&font);
	return font.Size();
}


static void
check_font_size(const char* name, float size)
{
	const bool ok = fabs(size - kFontSize) < 0.01;
	report(name, ok);
	if (!ok)
		printf("\tfont size is %g instead of %g\n", size, kFontSize);
}


int
main()
{
	signal(SIGALRM, timed_out);
	alarm(30);

	// Without a status argument, BApplication exits by itself on an error.
	status_t status;
	BApplication app("application/x-vnd.Renku-ScaledTextTest", &status);
	if (status != B_OK)
		cannot_run("cannot connect to app_server");

	// What it has to look like: scaled while attached
	Canvas plain;
	Canvas scaled;
	Canvas scaledTwice;
	BView* view = create_view();
	plain.Add(view);
	plain.Draw(view);

	view = create_view();
	scaled.Add(view);
	view->SetScale(2);
	scaled.Draw(view);

	view = create_view();
	scaledTwice.Add(view);
	view->SetScale(4);
	scaledTwice.Draw(view);

	if (plain.IsEmpty() || plain == scaled || scaled == scaledTwice)
		cannot_run("the scale makes no difference");

	{
		Canvas canvas;
		view = create_view();
		view->SetScale(2);
		canvas.Add(view);
		canvas.Draw(view);
		report("scaled before it is attached", canvas == scaled);

		view->PushState();
		canvas.Draw(view);
		report("the same in a pushed state", canvas == scaled);
		view->SetScale(2);
		canvas.Draw(view);
		report("the same with a scale in the pushed state",
			canvas == scaledTwice);
		view->PopState();
		canvas.Draw(view);
		report("the same after PopState()", canvas == scaled);
	}
	{
		Canvas canvas;
		view = create_view();
		canvas.Add(view);
		view->SetScale(2);
		view->RemoveSelf();
		BFont font;
		view->GetFont(&font);
		check_font_size("GetFont() of a removed view", font.Size());

		canvas.Add(view);
		canvas.Draw(view);
		report("removed and added again", canvas == scaled);
		view->SetScale(1);
		canvas.Draw(view);
		report("the same with the scale reset", canvas == plain);
	}
	{
		// Only the topmost state is kept, and it has no scale of its own.
		Canvas canvas;
		view = create_view();
		canvas.Add(view);
		view->SetScale(2);
		view->PushState();
		view->RemoveSelf();
		canvas.Add(view);
		canvas.Draw(view);
		report("removed in a pushed state and added again", canvas == plain);
	}
	{
		Canvas canvas;
		view = create_view();
		canvas.Add(view);
		view->SetScale(2);
		check_font_size("GetFont() from app_server", server_font_size(view));
		view->PushState();
		check_font_size("GetFont() from app_server in a pushed state",
			server_font_size(view));

		// as programs do to change only a part of the font
		BFont font;
		view->GetFont(&font);
		view->SetFont(&font);
		canvas.Draw(view);
		report("setting the font it already has", canvas == scaled);
	}

	printf("%s: %d checks failed\n", sFailures == 0 ? "PASS" : "FAIL",
		sFailures);
	return sFailures == 0 ? 0 : 1;
}
