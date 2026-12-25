/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef TRACKER_TAB_BAR_H
#define TRACKER_TAB_BAR_H


#include <View.h>
#include <String.h>


class BMessage;

namespace BPrivate {


// messages sent by the tab bar to its window; handled by
// BContainerWindow
const uint32 kMsgTabSelected = 'TBsl';
const uint32 kMsgTabCloseRequested = 'TBcl';
const uint32 kMsgTabNewRequested = 'TBnw';

// A horizontal tab bar for folder windows, modeled on the macOS
// Finder: one row of tabs, a "+" button on the right, close buttons
// on hover-capable tabs. Supports any number of tabs; tabs shrink
// to fit and truncate their labels.
class BTabBar : public BView {
public:
								BTabBar();
	virtual						~BTabBar();

	virtual	void				AttachedToWindow();
	virtual	void				Draw(BRect updateRect);
	virtual	void				MouseDown(BPoint where);
	virtual	BSize				MinSize();
	virtual	BSize				PreferredSize();
	virtual	BSize				MaxSize();

			void				AddTab(const char* title);
			void				RemoveTab(int32 index);
			void				RemoveAllTabs();
			void				SetTabTitle(int32 index, const char* title);
			void				SetCurrentTab(int32 index);
			void				SetTabsEnabled(bool enabled);
			int32				CurrentTab() const { return fCurrent; }
			int32				CountTabs() const { return fTabCount; }

private:
			struct Tab {
				BString			title;
				BRect			frame;
				BRect			closeFrame;
			};

			void				_EnsureCapacity(int32 count);
			void				_UpdateVisibility();
			void				_Layout();
			int32				_HitTestTab(BPoint where, bool* hitClose,
									bool* hitPlus) const;

private:
			Tab*				fTabs;
			int32				fTabCount;
			int32				fTabCapacity;
			int32				fCurrent;
			bool				fTabsEnabled;
			BRect				fPlusFrame;
};

} // namespace BPrivate

#endif // TRACKER_TAB_BAR_H
