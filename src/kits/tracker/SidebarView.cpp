/*
 * Copyright 2026, RenkuOS contributors.
 * SPDX-License-Identifier: MIT
 */


#include "SidebarView.h"

#include <Application.h>
#include <Bitmap.h>
#include <Directory.h>
#include <Entry.h>
#include <File.h>
#include <FindDirectory.h>
#include <Font.h>
#include <MenuItem.h>
#include <Message.h>
#include <NodeInfo.h>
#include <NodeMonitor.h>
#include <Path.h>
#include <PopUpMenu.h>
#include <Size.h>
#include <Volume.h>
#include <VolumeRoster.h>
#include <Window.h>

#include <string.h>

#include "Commands.h"
#include "Navigator.h"


namespace BPrivate {


static const float kIconWidth = 16.0f;
static const float kIconLabelGap = 6.0f;
static const float kEntryIndent = 14.0f;
static const float kLabelPadding = 4.0f;

const uint32 kMsgSidebarRemoveFavorite = 'SBrf';

static const char* kSidebarSettingsFile = "Tracker/sidebar";
static const char* kFavoritesField = "favorite";
static const char* kFavoritesPathField = "favorite_path";


// #pragma mark - SidebarItem


SidebarItem::SidebarItem(const char* label, const entry_ref* ref,
	BBitmap* icon, SidebarItemType type, bool isFavorite, const char* path)
	:
	fLabel(label != NULL ? label : ""),
	fHasRef(ref != NULL),
	fPath(path != NULL ? path : ""),
	fIcon(icon),
	fType(type),
	fIsFavorite(isFavorite),
	fBroken(false)
{
	if (ref != NULL)
		fRef = *ref;
}


void
SidebarItem::SetRef(const entry_ref* ref)
{
	fHasRef = ref != NULL;
	if (ref != NULL)
		fRef = *ref;
}


void
SidebarItem::SetIcon(BBitmap* icon)
{
	// takes ownership; the broken state nulls the icon, so healing a
	// favourite has to hand the real one back through here
	delete fIcon;
	fIcon = icon;
}


void
SidebarItem::SetPath(const char* path)
{
	fPath = path != NULL ? path : "";
}


SidebarItem::~SidebarItem()
{
	delete fIcon;
}


void
SidebarItem::Update(BView* owner, const BFont* font)
{
	float height;
	if (fType == kSidebarHeader)
		height = font->Size() + 2.0f * kLabelPadding + 6.0f;
	else {
		height = font->Size() + 2.0f * kLabelPadding;
		if (height < kIconWidth + 2.0f * kLabelPadding)
			height = kIconWidth + 2.0f * kLabelPadding;
	}
	SetHeight(height);
	SetWidth(owner->Bounds().Width());
}


void
SidebarItem::DrawItem(BView* owner, BRect frame, bool complete)
{
	rgb_color base = ui_color(B_PANEL_BACKGROUND_COLOR);
	rgb_color text = ui_color(B_LIST_ITEM_TEXT_COLOR);

	if (IsSelected()) {
		base = ui_color(B_LIST_SELECTED_BACKGROUND_COLOR);
		text = ui_color(B_LIST_SELECTED_ITEM_TEXT_COLOR);
	}

	owner->SetLowColor(base);
	owner->FillRect(frame, B_SOLID_LOW);

	if (fType == kSidebarHeader) {
		BFont font;
		owner->GetFont(&font);
		BFont originalFont(font);
		font.SetFace(B_BOLD_FACE);
		owner->SetFont(&font);

		rgb_color headerColor = ui_color(B_PANEL_TEXT_COLOR);
		headerColor.alpha = 140;
		owner->SetHighColor(headerColor);

		font_height fh;
		font.GetHeight(&fh);
		float baseline = frame.bottom - kLabelPadding - fh.descent;
		owner->DrawString(fLabel.String(),
			BPoint(frame.left + 6.0f, baseline));
		// restore the original font or every following item inherits
		// the bold face
		owner->SetFont(&originalFont);
		return;
	}

	float x = frame.left + kEntryIndent;
	float iconTop = frame.top + (frame.Height() - kIconWidth) / 2.0f;
	if (fIcon != NULL) {
		owner->SetDrawingMode(B_OP_ALPHA);
		owner->DrawBitmap(fIcon, BPoint(x, iconTop));
		owner->SetDrawingMode(B_OP_COPY);
	}
	x += kIconWidth + kIconLabelGap;

	if (fBroken)
		text.alpha = 120;
	owner->SetHighColor(text);

	BFont font;
	owner->GetFont(&font);
	font_height fh;
	font.GetHeight(&fh);
	float baseline = frame.top
		+ (frame.Height() + fh.ascent + fh.descent) / 2.0f - fh.descent;

	BString truncated(fLabel);
	float maxWidth = frame.right - x - 4.0f;
	if (maxWidth > 0)
		owner->TruncateString(&truncated, B_TRUNCATE_MIDDLE, maxWidth);
	owner->DrawString(truncated.String(), BPoint(x, baseline));
}


// #pragma mark - BSidebarView


BSidebarView::BSidebarView()
	:
	BListView("SidebarList", B_SINGLE_SELECTION_LIST),
	fContextMenu(NULL),
	fInitStatus(B_OK),
	fNavigating(false),
	fDragCandidate(-1),
	fDropTarget(-1),
	fDropAfter(false),
	fMouseDownIndex(-1),
	fMouseDownButtons(0)
{
	SetViewColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	SetLowColor(ui_color(B_PANEL_BACKGROUND_COLOR));
	SetFont(be_plain_font);
	SetExplicitMinSize(BSize(150, B_SIZE_UNSET));
	SetExplicitPreferredSize(BSize(170, B_SIZE_UNLIMITED));
}


BSidebarView::~BSidebarView()
{
	delete fContextMenu;
}


void
BSidebarView::AttachedToWindow()
{
	BListView::AttachedToWindow();

	fNavigating = true;
	_Populate();
	fNavigating = false;

	status_t status = watch_node(NULL, B_WATCH_MOUNT, BMessenger(this));
	if (status != B_OK)
		fInitStatus = status;
}


void
BSidebarView::DetachedFromWindow()
{
	watch_node(NULL, B_STOP_WATCHING, BMessenger(this));
	BListView::DetachedFromWindow();
}


void
BSidebarView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case B_NODE_MONITOR:
		{
			int32 opcode = 0;
			if (message->FindInt32("opcode", &opcode) == B_OK
				&& (opcode == B_DEVICE_MOUNTED
					|| opcode == B_DEVICE_UNMOUNTED)) {
				_RebuildLocations();
				_ValidateFavorites();
			}
			break;
		}

		default:
		{
			// accept dropped refs as new favorites; this covers
			// B_SIMPLE_DATA as well as Tracker's own drag messages,
			// both of which carry "refs" fields
			entry_ref ref;
			if (message->FindRef("refs", &ref) == B_OK) {
				_ReloadFavoritesFromDisk();
				bool added = false;
				for (int32 i = 0;
					message->FindRef("refs", i, &ref) == B_OK; i++) {
					if (_AddFavorite(ref) == B_OK)
						added = true;
				}
				if (added)
					_SaveFavorites();
				break;
			}
			BListView::MessageReceived(message);
			break;
		}
	}
}


void
BSidebarView::MouseDown(BPoint where)
{
	int32 buttons = 0;
	if (Window() != NULL && Window()->CurrentMessage() != NULL)
		Window()->CurrentMessage()->FindInt32("buttons", &buttons);

	int32 index = IndexOf(where);

	if ((buttons & B_SECONDARY_MOUSE_BUTTON) != 0 && index >= 0) {
		// selection changes caused by this press must not navigate
		// yet: a right-click invokes a menu, it is not a decision to
		// navigate. suppressing navigation covers the Select() below
		fMouseDownIndex = index;
		Select(index);
		SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(index));
		if (item != NULL && item->IsFavorite() && !item->IsHeader()) {
			if (fContextMenu == NULL) {
				fContextMenu = new BPopUpMenu("SidebarContext", false, false);
				fContextMenu->AddItem(new BMenuItem("Remove from Favourites",
					new BMessage(kMsgSidebarRemoveFavorite)));
			}
			BMenuItem* picked = fContextMenu->Go(ConvertToScreen(where),
				true, false, false);
			if (picked != NULL && picked->Message() != NULL
				&& picked->Message()->what == kMsgSidebarRemoveFavorite) {
				_RemoveFavoriteAt(index);
			}
			// the menu runs synchronously inside this mouse-down and
			// consumes the rest of the gesture, so the press ends here:
			// reset the click state or keyboard navigation would stay
			// suppressed forever after
			fMouseDownIndex = -1;
			fMouseDownButtons = 0;
			return;
		}
	}

	SidebarItem* item = index >= 0
		? dynamic_cast<SidebarItem*>(ItemAt(index)) : NULL;
	if ((buttons & B_PRIMARY_MOUSE_BUTTON) != 0 && item != NULL
		&& item->IsFavorite() && !item->IsHeader())
		fDragCandidate = index;
	else
		fDragCandidate = -1;

	// selection changes caused by this press must not navigate yet:
	// a click only navigates when it ends as a click, not a drag or
	// a menu invocation. the button is remembered with the press: only
	// a completed primary-button click may navigate in MouseUp()
	fMouseDownIndex = index;
	fMouseDownButtons = buttons;
	BListView::MouseDown(where);
}


void
BSidebarView::MouseMoved(BPoint where, uint32 transit,
	const BMessage* dragMessage)
{
	if (fDragCandidate >= 0) {
		int32 buttons = 0;
		if (Window() != NULL && Window()->CurrentMessage() != NULL)
			Window()->CurrentMessage()->FindInt32("buttons", &buttons);

		if ((buttons & B_PRIMARY_MOUSE_BUTTON) == 0) {
			// button released without MouseUp reaching us (e.g. the
			// pointer left the view); cancel any pending drag
			_ResetDragState();
			fMouseDownIndex = -1;
			fMouseDownButtons = 0;
		} else {
			int32 target = IndexOf(where);
			// the lower half of an item means "insert after it": that is
			// the only way to express the last position, since no item
			// follows the last favourite inside the section
			bool after = false;
			if (target >= 0) {
				BRect frame = ItemFrame(target);
				after = where.y >= frame.top + frame.Height() / 2;
			}
			bool valid = _IsValidDropTarget(target);
			if ((target != fDropTarget || after != fDropAfter) && valid) {
				fDropTarget = target;
				fDropAfter = after;
				Invalidate();
			} else if ((!valid || target < 0) && fDropTarget >= 0) {
				fDropTarget = -1;
				fDropAfter = false;
				Invalidate();
			}
		}
	}
	BListView::MouseMoved(where, transit, dragMessage);
}


void
BSidebarView::MouseUp(BPoint where)
{
	bool reordered = false;
	if (fDragCandidate >= 0) {
		int32 target = IndexOf(where);
		if (_IsValidDropTarget(target)) {
			if (fDropAfter)
				target++;
			if (target != fDragCandidate) {
				_MoveFavorite(fDragCandidate, target);
				reordered = true;
			}
		}
		_ResetDragState();
	}

	if (!reordered) {
		int32 index = IndexOf(where);
		if (index >= 0 && index == fMouseDownIndex
			&& (fMouseDownButtons & B_PRIMARY_MOUSE_BUTTON) != 0) {
			SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(index));
			if (item != NULL && !item->IsHeader() && item->HasRef()) {
				// a completed click: the press selected nothing yet if
				// the item already was selected, so navigate from here
				// rather than relying on SelectionChanged alone
				fNavigating = true;
				Select(index);
				fNavigating = false;
				_NavigateTo(*item->Ref());
			}
		}
	}

	// the press state must survive the base-class MouseUp(): releasing
	// on a different row or outside the list makes BListView select or
	// re-select an item, and with the guard already cleared that
	// selection change would navigate - the exact gesture this design
	// says must never navigate. only after the base call is the press
	// really over
	BListView::MouseUp(where);
	fMouseDownIndex = -1;
	fMouseDownButtons = 0;
}


void
BSidebarView::Draw(BRect updateRect)
{
	BListView::Draw(updateRect);

	// insertion marker while reordering favorites: the top edge of the
	// target for insert-before, the bottom one for insert-after
	if (fDropTarget >= 0 && fDropTarget < CountItems()) {
		BListItem* item = ItemAt(fDropTarget);
		if (item != NULL) {
			BRect frame = ItemFrame(fDropTarget);
			float y = fDropAfter ? frame.bottom : frame.top;
			SetHighColor(ui_color(B_CONTROL_HIGHLIGHT_COLOR));
			StrokeLine(BPoint(frame.left + kEntryIndent, y),
				BPoint(frame.right - 4.0f, y));
			StrokeLine(BPoint(frame.left + kEntryIndent, y + 1.0f),
				BPoint(frame.right - 4.0f, y + 1.0f));
		}
	}
}

bool
BSidebarView::_IsValidDropTarget(int32 index) const
{
	if (index < 0)
		return false;
	SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(index));
	if (item == NULL)
		return false;
	// the Locations header accepts drops with insert-before semantics:
	// that is the end of the Favourites section, and combined with the
	// lower-half insert-after rule every position stays reachable
	if (item->IsHeader())
		return item->Label() == "Locations";
	// reordering is only meaningful inside the Favourites section
	return item->IsFavorite();
}

static BString
_RefKey(const entry_ref& ref)
{
	// a flat string key for comparing two entry_refs by value: the
	// fields that identify the entry, concatenated. entry_ref's own
	// operator== is no use here because the comparison must survive
	// the reload that replaces every item in the list.
	BString key;
	key.SetToFormat("%" B_PRIdDEV ":%" B_PRIdINO ":", ref.device,
		ref.directory);
	key << ref.name;
	return key;
}


/*!	The identity key of a favourite: its path where one is known,
	otherwise the flat ref key. the path is primary because it survives
	a remount of the volume, which the device id inside the entry_ref
	does not.
*/
static BString
_ItemKey(const SidebarItem* item)
{
	if (!item->Path().IsEmpty())
		return item->Path();
	if (item->HasRef())
		return _RefKey(*item->Ref());
	return BString();
}


void
BSidebarView::_MoveFavorite(int32 fromIndex, int32 toIndex)
{
	if (fromIndex == toIndex)
		return;

	SidebarItem* moved = dynamic_cast<SidebarItem*>(ItemAt(fromIndex));
	if (moved == NULL || !moved->IsFavorite() || moved->IsHeader())
		return;
	BString movedKey = _ItemKey(moved);
	if (movedKey.IsEmpty())
		return;

	_ReloadFavoritesFromDisk();

	// find the favourite again after the reload. the section bounds are
	// recomputed against the reloaded list: the drop index from before
	// the reload means nothing if another window changed the list in
	// the meantime
	int32 currentIndex = -1;
	int32 sectionStart = -1;
	int32 sectionEnd = CountItems();
	for (int32 i = 0; i < CountItems(); i++) {
		SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (item == NULL)
			continue;
		if (item->IsHeader() && item->Label() == "Favourites")
			sectionStart = i;
		if (item->IsHeader() && item->Label() == "Locations"
			&& sectionEnd == CountItems()) {
			sectionEnd = i;
		}
		if (item->IsFavorite() && !item->IsHeader()
			&& _ItemKey(item) == movedKey && currentIndex < 0)
			currentIndex = i;
	}
	if (currentIndex < 0)
		return;

	// clamp the target into the favourites section of the reloaded list
	if (toIndex <= sectionStart)
		toIndex = sectionStart + 1;
	if (toIndex > sectionEnd)
		toIndex = sectionEnd;

	// the insertion marker draws at the top edge of the drop target,
	// meaning "insert before this item". removing the dragged item first
	// shifts every later index down by one, so a downward move must
	// insert one earlier to land where the marker promised
	int32 insertAt = toIndex;
	if (currentIndex < toIndex)
		insertAt = toIndex - 1;

	fNavigating = true;
	BListItem* item = RemoveItem(currentIndex);
	if (item != NULL) {
		if (!AddItem(item, insertAt)) {
			// never drop the favourite: put it back where it was and
			// leave the persisted list alone
			if (!AddItem(item, currentIndex))
				AddItem(item);
		} else {
			Select(insertAt);
		}
	}
	fNavigating = false;
	_SaveFavorites();
	Invalidate();
}

void
BSidebarView::_ResetDragState()
{
	bool hadTarget = fDropTarget >= 0;
	fDragCandidate = -1;
	fDropTarget = -1;
	if (hadTarget)
		Invalidate();
}


void
BSidebarView::SelectionChanged()
{
	BListView::SelectionChanged();

	if (fNavigating)
		return;

	// a selection that changes while a mouse press is in flight is the
	// beginning of a click, a drag, or a menu invocation -- none of
	// them a decision to navigate. keyboard-driven selection has no
	// press in flight and still navigates immediately.
	if (fMouseDownIndex >= 0)
		return;

	int32 index = CurrentSelection();
	if (index < 0)
		return;

	SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(index));
	if (item == NULL || item->IsHeader() || !item->HasRef())
		return;

	_NavigateTo(*item->Ref());
}


// #pragma mark - population


void
BSidebarView::_Populate()
{
	MakeEmpty();

	AddItem(new SidebarItem("Favourites", NULL, NULL, kSidebarHeader, false));

	// standard entries resolved through find_directory, so they keep
	// working on installations with relocated system layout
	BPath path;
	entry_ref ref;

	if (find_directory(B_USER_DIRECTORY, &path) == B_OK
		&& get_ref_for_path(path.Path(), &ref) == B_OK) {
		AddItem(new SidebarItem("Home", &ref, _IconForRef(ref),
			kSidebarEntry, false));
	}

	BPath desktopPath;
	if (find_directory(B_USER_DIRECTORY, &path) == B_OK
		&& (desktopPath.SetTo(path.Path()), desktopPath.Append("Desktop"))
			== B_OK
		&& get_ref_for_path(desktopPath.Path(), &ref) == B_OK) {
		AddItem(new SidebarItem("Desktop", &ref, _IconForRef(ref),
			kSidebarEntry, false));
	}

	if (find_directory(B_SYSTEM_APPS_DIRECTORY, &path) == B_OK
		&& get_ref_for_path(path.Path(), &ref) == B_OK) {
		AddItem(new SidebarItem("Applications", &ref, _IconForRef(ref),
			kSidebarEntry, false));
	}

	_LoadFavorites();
	_RebuildLocations();
}


void
BSidebarView::_RebuildLocations()
{
	// drop everything below the Locations header, then re-add volumes;
	// favourites live above it and stay untouched
	int32 headerIndex = -1;
	for (int32 i = 0; i < CountItems(); i++) {
		SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (item != NULL && item->IsHeader()
			&& item->Label() == "Locations") {
			headerIndex = i;
			break;
		}
	}

	if (headerIndex < 0) {
		AddItem(new SidebarItem("Locations", NULL, NULL, kSidebarHeader,
			false));
		headerIndex = CountItems() - 1;
	} else {
		fNavigating = true;
		while (CountItems() > headerIndex + 1) {
			BListItem* item = RemoveItem(CountItems() - 1);
			delete item;
		}
		fNavigating = false;
	}

	BVolumeRoster roster;
	BVolume volume;
	while (roster.GetNextVolume(&volume) == B_OK) {
		if (!volume.IsPersistent())
			continue;

		BDirectory root;
		if (volume.GetRootDirectory(&root) != B_OK)
			continue;

		BEntry entry;
		if (root.GetEntry(&entry) != B_OK)
			continue;

		entry_ref ref;
		if (entry.GetRef(&ref) != B_OK)
			continue;

		// only expose volumes mounted at the root level ("/" or "/Name");
		// packagefs mounts such as /boot/system are implementation
		// details, not user-facing locations
		BPath volumePath(&ref);
		if (volumePath.InitCheck() != B_OK)
			continue;
		const char* pathStr = volumePath.Path();
		if (pathStr == NULL)
			continue;
		int slashes = 0;
		for (const char* p = pathStr; *p != '\0'; p++) {
			if (*p == '/')
				slashes++;
		}
		if (slashes > 1)
			continue;

		char name[B_FILE_NAME_LENGTH];
		if (volume.GetName(name) != B_OK || name[0] == '\0')
			strlcpy(name, ref.name, sizeof(name));

		AddItem(new SidebarItem(name, &ref, _IconForRef(ref),
			kSidebarEntry, false));
	}
}


// #pragma mark - favorites


status_t
BSidebarView::_AddFavorite(const entry_ref& ref, bool requireExists)
{
	BEntry entry(&ref, true);
	bool exists = entry.InitCheck() == B_OK && entry.Exists();
	if (requireExists) {
		// only directories can be favourited meaningfully; entries that
		// do not exist at all are rejected when the user adds them
		if (!exists || !entry.IsDirectory())
			return B_BAD_VALUE;
	}

	// the path is the favourite's identity. the entry_ref alone is not:
	// it carries the volume's device id, and a remounted volume gets a
	// new one, so a ref-keyed favourite would never resolve again even
	// though the same volume came back under the same name
	BString pathString;
	if (exists) {
		BPath entryPath(&entry);
		if (entryPath.InitCheck() == B_OK)
			pathString = entryPath.Path();
	}

	// deduplicate by path, falling back to node or ref identity for
	// entries whose path could not be resolved
	for (int32 i = 0; i < CountItems(); i++) {
		SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (item == NULL || !item->IsFavorite())
			continue;
		if (!pathString.IsEmpty() && item->Path() == pathString)
			return B_OK; // already present, not an error
		if (item->HasRef() && *item->Ref() == ref)
			return B_OK; // already present, not an error
	}

	BBitmap* icon = _IconForRef(ref);
	SidebarItem* item = new(std::nothrow) SidebarItem(ref.name, &ref, icon,
		kSidebarEntry, true, pathString.String());
	if (item == NULL)
		return B_NO_MEMORY;

	return _InsertFavoriteItem(item);
}


/*!	Inserts a favorite item before the Locations header, i.e. at the end
	of the Favourites section. Takes ownership of the item.
*/
status_t
BSidebarView::_InsertFavoriteItem(SidebarItem* item)
{
	int32 insertIndex = CountItems();
	for (int32 i = 0; i < CountItems(); i++) {
		SidebarItem* check = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (check != NULL && check->IsHeader()
			&& check->Label() == "Locations") {
			insertIndex = i;
			break;
		}
	}

	fNavigating = true;
	bool ok = AddItem(item, insertIndex);
	fNavigating = false;
	if (!ok) {
		delete item;
		return B_ERROR;
	}
	return B_OK;
}


void
BSidebarView::_RemoveFavoriteAt(int32 index)
{
	SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(index));
	if (item == NULL || !item->IsFavorite() || item->IsHeader())
		return;

	// indices are meaningless after the reload, so remember which
	// favourite is being removed and find it again by identity. the
	// path is the primary key: it is stable across remounts, which the
	// device id inside the entry_ref is not
	BString removedKey = _ItemKey(item);
	if (removedKey.IsEmpty())
		return;
	_ReloadFavoritesFromDisk();

	for (int32 i = 0; i < CountItems(); i++) {
		item = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (item != NULL && item->IsFavorite() && !item->IsHeader()
			&& _ItemKey(item) == removedKey) {
			fNavigating = true;
			delete RemoveItem(i);
			fNavigating = false;
			break;
		}
	}
	_SaveFavorites();
}


void
BSidebarView::_ReloadFavoritesFromDisk()
{
	// drop the in-memory favourites and read the persisted list again.
	// every window keeps its own copy of the list but saves all of it,
	// so mutating a stale copy erases changes made in other windows.
	// reloading first makes each mutation apply to the current state;
	// the remaining race window shrinks from minutes to microseconds.
	fNavigating = true;
	for (int32 i = CountItems() - 1; i >= 0; i--) {
		SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (item != NULL && item->IsFavorite() && !item->IsHeader())
			delete RemoveItem(i);
	}
	fNavigating = false;
	_LoadFavorites();
}


void
BSidebarView::_LoadFavorites()
{
	BPath path;
	if (find_directory(B_USER_SETTINGS_DIRECTORY, &path) != B_OK
		|| path.Append(kSidebarSettingsFile) != B_OK)
		return;

	BFile file(path.Path(), B_READ_ONLY);
	if (file.InitCheck() != B_OK)
		return;

	BMessage settings;
	if (settings.Unflatten(&file) != B_OK)
		return;

	// favourites persist as paths, not entry_refs: a ref carries the
	// volume's device id, and a remounted volume gets a new one, so a
	// ref-keyed favourite would never resolve again even though the
	// volume came back under the same name. entries that do not resolve
	// right now are kept anyway and shown dimmed: dropping them would
	// erase the favourite on the next save.
	BString favoritePath;
	for (int32 i = 0;
		settings.FindString(kFavoritesPathField, i, &favoritePath) == B_OK;
		i++) {
		_AddFavoriteByPath(favoritePath.String());
	}

	// migration: the short-lived ref format. the path is derived where
	// the entry resolves; entries that no longer do are dropped here,
	// since nothing about them can be recovered anyway
	entry_ref ref;
	for (int32 i = 0; settings.FindRef(kFavoritesField, i, &ref) == B_OK;
		i++) {
		BEntry entry(&ref, true);
		if (entry.InitCheck() == B_OK && entry.Exists())
			_AddFavorite(ref, false);
	}
}


/*!	Adds one favourite by its persisted path. Entries that resolve are
	added whole; entries that do not are kept dimmed, so they survive
	the save round trip and come back when their volume mounts again.
*/
status_t
BSidebarView::_AddFavoriteByPath(const char* path)
{
	if (path == NULL || path[0] == '\0')
		return B_BAD_VALUE;

	// deduplicate against the path identity first
	for (int32 i = 0; i < CountItems(); i++) {
		SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (item != NULL && item->IsFavorite() && item->Path() == path)
			return B_OK;
	}

	BEntry entry(path, true);
	bool exists = entry.InitCheck() == B_OK && entry.Exists();

	if (exists) {
		entry_ref ref;
		if (entry.GetRef(&ref) == B_OK)
			return _AddFavorite(ref, false);
	}

	// unresolved: keep the favourite with its path as the only identity.
	// the label is the leaf component, same as a resolved entry's
	// ref.name would be
	const char* leaf = strrchr(path, '/');
	leaf = leaf != NULL ? leaf + 1 : path;

	BBitmap* icon = _IconForPath(path);
	SidebarItem* item = new(std::nothrow) SidebarItem(leaf, NULL, icon,
		kSidebarEntry, true, path);
	if (item == NULL)
		return B_NO_MEMORY;
	item->SetBroken(true);
	return _InsertFavoriteItem(item);
}


status_t
BSidebarView::_SaveFavorites() const
{
	BMessage settings;
	for (int32 i = 0; i < CountItems(); i++) {
		SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (item != NULL && item->IsFavorite() && !item->Path().IsEmpty())
			settings.AddString(kFavoritesPathField, item->Path());
	}

	BPath path;
	status_t status = find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	if (status != B_OK)
		return status;
	if ((status = path.Append("Tracker")) == B_OK) {
		// make sure the directory exists; create_directory silently
		// succeeds if it already does
		create_directory(path.Path(), 0777);
		status = path.Append("sidebar");
	}
	if (status != B_OK)
		return status;

	BFile file;
	status = file.SetTo(path.Path(), B_WRITE_ONLY | B_CREATE_FILE
		| B_ERASE_FILE);
	if (status != B_OK)
		return status;

	return settings.Flatten(&file);
}


void
BSidebarView::_ValidateFavorites()
{
	// re-resolve every favourite by its path. a volume that was mounted
	// since the last check heals the entry: the reference is refreshed
	// (its device id is current again) and the dimming clears. one that
	// went away dims the entry but keeps it.
	for (int32 i = 0; i < CountItems(); i++) {
		SidebarItem* item = dynamic_cast<SidebarItem*>(ItemAt(i));
		if (item == NULL || !item->IsFavorite())
			continue;

		if (item->Path().IsEmpty()) {
			// no path known (migration corner): fall back to the ref
			if (!item->HasRef())
				continue;
			BEntry entry(item->Ref(), true);
			bool broken = entry.InitCheck() != B_OK || !entry.Exists();
			item->SetBroken(broken);
			continue;
		}

		BEntry entry(item->Path().String(), true);
		if (entry.InitCheck() == B_OK && entry.Exists()) {
			entry_ref ref;
			if (entry.GetRef(&ref) == B_OK) {
				item->SetRef(&ref);
				// the unresolved placeholder carried no icon; without
				// refreshing it here the healed favourite stays iconless
				// until the item is recreated
				if (item->IsBroken())
					item->SetIcon(_IconForRef(ref));
			}
			item->SetBroken(false);
		} else {
			item->SetBroken(true);
		}
	}
	Invalidate();
}


// #pragma mark - navigation / icons


void
BSidebarView::_NavigateTo(const entry_ref& ref)
{
	BEntry entry(&ref, true);
	if (entry.InitCheck() != B_OK || !entry.Exists())
		return;

	if (!entry.IsDirectory()) {
		// files are opened rather than navigated to
		entry_ref resolved = ref;
		BMessage message(B_REFS_RECEIVED);
		message.AddRef("refs", &resolved);
		be_app->PostMessage(&message);
		return;
	}

	// same mechanism the navigator toolbar uses: switch this window's
	// directory in place, preserving navigation history semantics
	BMessage message(kSwitchDirectory);
	entry_ref resolved = ref;
	message.AddRef("refs", &resolved);
	message.AddInt32("action", kActionSet);

	fNavigating = true;
	if (Window() != NULL)
		Window()->PostMessage(&message);
	fNavigating = false;
}


BBitmap*
BSidebarView::_IconForRef(const entry_ref& ref)
{
	BBitmap* bitmap = new(std::nothrow) BBitmap(BRect(0, 0, 15, 15), B_RGBA32);
	if (bitmap == NULL)
		return NULL;
	if (BNodeInfo::GetTrackerIcon(&ref, bitmap, B_MINI_ICON) != B_OK) {
		delete bitmap;
		return NULL;
	}
	return bitmap;
}


/*!	Best-effort icon for a path that may not resolve. Broken favourites
	draw without an icon rather than not at all; DrawItem handles a
	NULL icon.
*/
BBitmap*
BSidebarView::_IconForPath(const char* path)
{
	BEntry entry(path, true);
	if (entry.InitCheck() != B_OK || !entry.Exists())
		return NULL;
	entry_ref ref;
	if (entry.GetRef(&ref) != B_OK)
		return NULL;
	return _IconForRef(ref);
}


} // namespace BPrivate
