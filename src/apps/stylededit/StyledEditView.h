/*
 * Copyright 2002-2007, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Mattias Sundblad
 *		Andrew Bachmann
 *		Axel Dörfler, axeld@pinc-software.de
 */
#ifndef STYLED_EDIT_VIEW_H
#define STYLED_EDIT_VIEW_H


#include <String.h>
#include <TextView.h>


class BFile;
class BHandler;
class BMessenger;
class BPositionIO;

class StyledEditView : public BTextView {
public:
						StyledEditView(BRect viewframe, BRect textframe,
							BHandler* handler);
	virtual				~StyledEditView();

	virtual	void		FrameResized(float width, float height);
	virtual	void		MessageReceived(BMessage* message);
	virtual	void		DeleteText(int32 start, int32 finish);
	virtual	void		InsertText(const char* text, int32 length,
							int32 offset,
							const text_run_array* runs = NULL);
	virtual	void		Select(int32 start, int32 finish);
	virtual	void		Copy(BClipboard* clipboard);
	virtual	void		Paste(BClipboard* clipboard);
	virtual	void		Undo(BClipboard* clipboard);

			void		Reset();
			void		SetSuppressChanges(bool suppressChanges);
			status_t	GetStyledText(BPositionIO* stream,
							const char* forceEncoding = NULL);
			status_t	WriteStyledEditFile(BFile* file);

			void 		SetEncoding(uint32 encoding);
			uint32		GetEncoding() const;

	// The document keeps its real sizes; they are shown at the scale.
	static	float		DocumentSize(float shownSize);
	static	float		ShownSize(float documentSize);

protected:
	virtual	void		GetDragParameters(BMessage* drag, BBitmap** bitmap,
							BPoint* point, BHandler** handler);

private:
			void		_UpdateStatus();
			void		_ScaleData(BMessage* message, float scale,
							bool toDocument);

			BMessenger*	fMessenger;
			bool		fSuppressChanges;
			BString		fEncoding;
			float		fUIScale;
			float		fUndoScale;
			float		fInsertFactor;
			bool		fInUndo;
};


#endif	// STYLED_EDIT_VIEW_H
