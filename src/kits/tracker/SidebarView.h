/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */
#ifndef SIDEBAR_VIEW_H
#define SIDEBAR_VIEW_H


#include <ListView.h>
#include <Entry.h>
#include <String.h>


class BBitmap;
class BMessage;
class BPopUpMenu;

namespace BPrivate {

enum SidebarItemType {
	kSidebarHeader,
	kSidebarEntry
};

class SidebarItem : public BListItem {
public:
								SidebarItem(const char* label, const entry_ref* ref,
									BBitmap* icon, SidebarItemType type,
									bool isFavorite);
	virtual						~SidebarItem();

	virtual	void				DrawItem(BView* owner, BRect frame,
									bool complete);
	virtual	void				Update(BView* owner, const BFont* font);

			const entry_ref*	Ref() const { return &fRef; }
			bool				HasRef() const { return fHasRef; }
			bool				IsFavorite() const { return fIsFavorite; }
			bool				IsHeader() const
									{ return fType == kSidebarHeader; }
			const BString&			Label() const { return fLabel; }
			void				SetBroken(bool broken) { fBroken = broken; }

private:
			BString				fLabel;
			entry_ref			fRef;
			bool				fHasRef;
			BBitmap*			fIcon;
			SidebarItemType		fType;
			bool				fIsFavorite;
			bool				fBroken;
};


class BSidebarView : public BListView {
public:
								BSidebarView();
	virtual						~BSidebarView();

	virtual	void				AttachedToWindow();
	virtual	void				DetachedFromWindow();
	virtual	void				MessageReceived(BMessage* message);
	virtual	void				MouseDown(BPoint where);
	virtual	void				MouseMoved(BPoint where, uint32 transit,
									const BMessage* dragMessage);
	virtual	void				MouseUp(BPoint where);
	virtual	void				Draw(BRect updateRect);
	virtual	void				SelectionChanged();

			status_t			InitCheck() const { return fInitStatus; }

private:
			void				_Populate();
			void				_RebuildLocations();
			void				_AddEntryItems();
			int32				_FirstLocationIndex() const;
			void				_AddStandardEntry(int32& index,
									const entry_ref& ref, const char* label);
			status_t			_AddFavorite(const entry_ref& ref);
			void				_RemoveFavoriteAt(int32 index);
			void				_LoadFavorites();
			status_t			_SaveFavorites() const;
			void				_NavigateTo(const entry_ref& ref);
			void				_ValidateFavorites();
			bool				_IsValidDropTarget(int32 index) const;
			void				_MoveFavorite(int32 fromIndex, int32 toIndex);
			void				_ResetDragState();
	static	BBitmap*			_IconForRef(const entry_ref& ref);

private:
			BPopUpMenu*			fContextMenu;
			status_t			fInitStatus;
			bool				fNavigating;
			int32				fDragCandidate;
			int32				fDropTarget;
};

} // namespace BPrivate

#endif // SIDEBAR_VIEW_H
