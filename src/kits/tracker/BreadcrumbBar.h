/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef BREADCRUMB_BAR_H
#define BREADCRUMB_BAR_H


#include <View.h>
#include <String.h>
#include <Entry.h>


class BMessage;

namespace BPrivate {


// A breadcrumb bar rendering the current directory path as a row of
// clickable segments, like the macOS Finder path bar. Clicking a
// segment navigates the window to that location.
class BBreadcrumbBar : public BView {
public:
								BBreadcrumbBar();
	virtual						~BBreadcrumbBar();

	virtual	void				AttachedToWindow();
	virtual	void				Draw(BRect updateRect);
	virtual	void				MouseDown(BPoint where);
	virtual	void				ResizeTo(float width, float height);
	virtual	BSize				MinSize();
	virtual	BSize				PreferredSize();

			void				SetPath(const char* path);

private:
			struct Segment {
				BString			label;
				BString			path;
				BRect			frame;
			};

			void				_Rebuild();
			int32				_HitTest(BPoint where) const;

private:
			BString				fPath;
			Segment*			fSegments;
			int32				fSegmentCount;
			int32				fSegmentCapacity;
			bool				fLayoutDirty;
};

} // namespace BPrivate

#endif // BREADCRUMB_BAR_H
