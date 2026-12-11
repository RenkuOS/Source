/*
 * Copyright 2002-2007, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Mattias Sundblad
 *		Andrew Bachmann
 *		Axel Dörfler, axeld@pinc-software.de
 */


#include "Constants.h"
#include "StyledEditView.h"

#include <CharacterSet.h>
#include <CharacterSetRoster.h>
#include <Clipboard.h>
#include <DataIO.h>
#include <File.h>
#include <fs_attr.h>
#include <InterfaceDefs.h>
#include <Message.h>
#include <Messenger.h>
#include <Node.h>
#include <Rect.h>
#include <TranslationUtils.h>
#include <UTF8.h>

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


using namespace BPrivate;


static const char* kRunArrayType = "application/x-vnd.Be-text_run_array";


static void
scale_runs(text_run_array* runs, float factor)
{
	for (int32 i = 0; i < runs->count; i++)
		runs->runs[i].font.SetSize(runs->runs[i].font.Size() * factor);
}


//!	From sizes shown at \a scale back to the real ones.
static void
unscale_runs(text_run_array* runs, float scale)
{
	for (int32 i = 0; i < runs->count; i++) {
		// in thousandths, so that a size comes back as it was
		runs->runs[i].font.SetSize(
			roundf(runs->runs[i].font.Size() / scale * 1000.0f) / 1000.0f);
	}
}


StyledEditView::StyledEditView(BRect viewFrame, BRect textBounds,
	BHandler* handler)
	:
	BTextView(viewFrame, "textview", textBounds, NULL, NULL,
		B_FOLLOW_ALL, B_FRAME_EVENTS | B_WILL_DRAW)
{
	SetViewUIColor(B_DOCUMENT_BACKGROUND_COLOR);
	SetLowUIColor(ViewUIColor());

	fMessenger = new BMessenger(handler);
	fSuppressChanges = false;
	fUIScale = ui_scale();
	fUndoScale = fUIScale;
	fInsertFactor = 1.0f;
	fInUndo = false;

	// disallow most control characters
	for (uint32 i = 0; i < B_SPACE; ++i) {
		if (i != B_TAB && i != B_ENTER)
			this->DisallowChar(i);
	}
}


StyledEditView::~StyledEditView()
{
	delete fMessenger;
}


void
StyledEditView::FrameResized(float width, float height)
{
	BTextView::FrameResized(width, height);
}


void
StyledEditView::MessageReceived(BMessage* message)
{
	if (message->WasDropped()) {
		// dragged text comes with its real sizes
		_ScaleData(message, ui_scale(), false);
		BTextView::MessageReceived(message);
		return;
	}

	if (message->what == B_FONTS_UPDATED) {
		float factor = ui_scale() / fUIScale;
		if (factor != 1.0f) {
			fUIScale = ui_scale();

			// the style used for what is typed next
			if (TextLength() == 0) {
				BFont font;
				uint32 sameProperties;
				GetFontAndColor(&font, &sameProperties);
				font.SetSize(font.Size() * factor);
				SetFontAndColor(&font, B_FONT_SIZE);
			} else {
				text_run_array* runs = RunArray(0, TextLength());
				if (runs != NULL) {
					scale_runs(runs, factor);
					SetRunArray(0, TextLength(), runs);
					FreeRunArray(runs);
				}
			}
		}
	}

	BTextView::MessageReceived(message);
}


void
StyledEditView::DeleteText(int32 start, int32 finish)
{
	if (!fInUndo)
		fUndoScale = ui_scale();
	if (!fSuppressChanges)
		fMessenger-> SendMessage(TEXT_CHANGED);

	BTextView::DeleteText(start, finish);
	_UpdateStatus();
}


void
StyledEditView::InsertText(const char* text, int32 length, int32 offset,
	const text_run_array* runs)
{
	if (!fInUndo)
		fUndoScale = ui_scale();
	if (!fSuppressChanges)
		fMessenger->SendMessage(TEXT_CHANGED);

	text_run_array* scaledRuns = NULL;
	if (runs != NULL && fInsertFactor != 1.0f) {
		scaledRuns = CopyRunArray(runs, runs->count);
		if (scaledRuns != NULL) {
			scale_runs(scaledRuns, fInsertFactor);
			runs = scaledRuns;
		}
	}

	BTextView::InsertText(text, length, offset, runs);
	FreeRunArray(scaledRuns);
	_UpdateStatus();
}


void
StyledEditView::Select(int32 start, int32 finish)
{
	fMessenger->SendMessage(start == finish ? DISABLE_ITEMS : ENABLE_ITEMS);
	BTextView::Select(start, finish);
	_UpdateStatus();
}


void
StyledEditView::Copy(BClipboard* clipboard)
{
	BTextView::Copy(clipboard);

	// The clipboard gets the real sizes. Cut() comes here, too.
	if (clipboard->Lock()) {
		BMessage* clip = clipboard->Data();
		if (clip != NULL && clip->HasData(kRunArrayType, B_MIME_TYPE)) {
			_ScaleData(clip, ui_scale(), true);
			clipboard->Commit();
		}
		clipboard->Unlock();
	}
}


void
StyledEditView::Paste(BClipboard* clipboard)
{
	// the clipboard has the real sizes
	fInsertFactor = ui_scale();
	BTextView::Paste(clipboard);
	fInsertFactor = 1.0f;
}


void
StyledEditView::Undo(BClipboard* clipboard)
{
	bool isRedo;
	undo_state state = UndoState(&isRedo);

	// The text put back was kept at the scale of then; pasted text has the
	// real sizes, as on the clipboard.
	if (state == B_UNDO_PASTE && isRedo)
		fInsertFactor = ui_scale();
	else
		fInsertFactor = ui_scale() / fUndoScale;
	fInUndo = true;
	BTextView::Undo(clipboard);
	fInUndo = false;
	fInsertFactor = 1.0f;

	if (state == B_UNDO_CUT && isRedo && clipboard->Lock()) {
		// cut again: to the clipboard with the real sizes
		BMessage* clip = clipboard->Data();
		if (clip != NULL && clip->HasData(kRunArrayType, B_MIME_TYPE)) {
			_ScaleData(clip, fUndoScale, true);
			clipboard->Commit();
		}
		clipboard->Unlock();
	}
}


void
StyledEditView::GetDragParameters(BMessage* drag, BBitmap** bitmap,
	BPoint* point, BHandler** handler)
{
	BTextView::GetDragParameters(drag, bitmap, point, handler);

	// dragged text leaves with its real sizes
	if (drag != NULL)
		_ScaleData(drag, ui_scale(), true);
}


void
StyledEditView::Reset()
{
	fSuppressChanges = true;
	SetText("");
	fEncoding = "";
	fSuppressChanges = false;
}


void
StyledEditView::SetSuppressChanges(bool suppressChanges)
{
	fSuppressChanges = suppressChanges;
}


status_t
StyledEditView::GetStyledText(BPositionIO* stream, const char* forceEncoding)
{
	if (forceEncoding != NULL)
		fEncoding = strcmp(forceEncoding, "auto") != 0 ? forceEncoding : "";

	fSuppressChanges = true;
	fInsertFactor = ui_scale();
		// the file has the real sizes
	status_t result = BTranslationUtils::GetStyledText(stream, this,
		fEncoding.String());
	fInsertFactor = 1.0f;
	fSuppressChanges = false;

	if (result != B_OK)
		return result;

	BNode* node = dynamic_cast<BNode*>(stream);
	if (node != NULL) {
		if (forceEncoding == NULL) {
			// get encoding
			if (node->ReadAttrString("be:encoding", &fEncoding) != B_OK) {
				// try to read as "int32"
				int32 encoding;
				ssize_t bytesRead = node->ReadAttr("be:encoding", B_INT32_TYPE, 0,
					&encoding, sizeof(encoding));
				if (bytesRead == (ssize_t)sizeof(encoding)) {
					if (encoding == 65535) {
						fEncoding = "UTF-8";
					} else {
						const BCharacterSet* characterSet
							= BCharacterSetRoster::GetCharacterSetByConversionID(encoding);
						if (characterSet != NULL)
							fEncoding = characterSet->GetName();
					}
				}
			}
		}
		// TODO: move those into BTranslationUtils::GetStyledText() as well?

		// restore alignment
		int32 align;
		ssize_t bytesRead = node->ReadAttr("alignment", 0, 0, &align, sizeof(align));
		if (bytesRead == (ssize_t)sizeof(align))
			SetAlignment((alignment)align);

		// restore wrapping
		bool wrap;
		bytesRead = node->ReadAttr("wrap", 0, 0, &wrap, sizeof(wrap));
		if (bytesRead == (ssize_t)sizeof(wrap)) {
			SetWordWrap(wrap);
			if (wrap == false) {
				BRect textRect;
				textRect = Bounds();
				textRect.OffsetTo(B_ORIGIN);
				textRect.InsetBy(TEXT_INSET, TEXT_INSET);
					// the width comes from stylededit R5. TODO: find a better way
				textRect.SetRightBottom(BPoint(1500.0, textRect.RightBottom().y));
				SetTextRect(textRect);
			}
		}
	}

	return result;
}


status_t
StyledEditView::WriteStyledEditFile(BFile* file)
{
	status_t status = BTranslationUtils::WriteStyledEditFile(this, file,
		fEncoding.String());
	if (status != B_OK || ui_scale() == 1.0f)
		return status;

	// It wrote the sizes as shown: write the real ones instead.
	attr_info info;
	text_run_array* runs = RunArray(0, TextLength());
	if (runs != NULL && file->GetAttrInfo("styles", &info) == B_OK) {
		unscale_runs(runs, ui_scale());
		int32 size = 0;
		void* flattened = FlattenRunArray(runs, &size);
		if (flattened == NULL
			|| file->WriteAttr("styles", B_RAW_TYPE, 0, flattened, size)
				!= size) {
			// better none than the wrong sizes
			file->RemoveAttr("styles");
		}
		free(flattened);
	}
	FreeRunArray(runs);

	return status;
}


void
StyledEditView::SetEncoding(uint32 encoding)
{
	fEncoding = "";
	if (encoding == 0)
		return;

	const BCharacterSet* set 
		= BCharacterSetRoster::GetCharacterSetByFontID(encoding);

	if (set != NULL)
		fEncoding = set->GetName();
}


uint32
StyledEditView::GetEncoding() const
{
	if (fEncoding == "")
		return 0;

	const BCharacterSet* set = 
		BCharacterSetRoster::FindCharacterSetByName(fEncoding.String());
	if (set != NULL)
		return set->GetFontID();

	return 0;
}


/*static*/ float
StyledEditView::DocumentSize(float shownSize)
{
	return roundf(shownSize / ui_scale() * 1000.0f) / 1000.0f;
}


/*static*/ float
StyledEditView::ShownSize(float documentSize)
{
	return documentSize * ui_scale();
}


/*!	Scales the text runs of clipboard or drag data in place: from the real
	sizes to those shown at \a scale, or back with \a toDocument.
*/
void
StyledEditView::_ScaleData(BMessage* message, float scale, bool toDocument)
{
	const void* data;
	ssize_t length;
	if (message == NULL || scale == 1.0f
		|| message->FindData(kRunArrayType, B_MIME_TYPE, &data, &length)
			!= B_OK
		|| length < (ssize_t)offsetof(text_run_array, runs)) {
		return;
	}

	void* buffer = malloc(length);
	if (buffer == NULL)
		return;
	memcpy(buffer, data, length);
	text_run_array* runs = (text_run_array*)buffer;

	ssize_t maxCount = (length - (ssize_t)offsetof(text_run_array, runs))
		/ (ssize_t)sizeof(text_run);
	if (runs->count >= 0 && runs->count <= maxCount) {
		if (toDocument)
			unscale_runs(runs, scale);
		else
			scale_runs(runs, scale);
		message->ReplaceData(kRunArrayType, B_MIME_TYPE, buffer, length);
	}
	free(buffer);
}


void
StyledEditView::_UpdateStatus()
{
	int32 selStart, selFinish;
	GetSelection(&selStart, &selFinish);

	int32 line = CurrentLine();
	int32 lineStart = OffsetAt(line);

	int32 column = 1;
	int32 tabSize = (int32)ceilf(TabWidth() / StringWidth("s"));
	for (int i = lineStart; i < selStart; i++) {
		unsigned char ch = ByteAt(i);
		if ((ch & 0xC0) != 0x80) {
			if (ch == '\t')
				while (column % tabSize)
					column++;
			column++;
		}
	}

	BMessage* message = new BMessage(UPDATE_STATUS);
	message->AddInt32("line", line + 1);
	message->AddInt32("column", column);
	message->AddString("encoding", fEncoding.String());
	fMessenger->SendMessage(message);
}
