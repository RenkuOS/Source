/*
 * Copyright 2001-2020 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Frans van Nispen (xlr8@tref.nl)
 *		Marc Flerackers (mflerackers@androme.be)
 *		John Scipione (jscipione@gmail.com)
 */


#include "TextInput.h"

#include <algorithm>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <InterfaceDefs.h>
#include <LayoutUtils.h>
#include <Message.h>
#include <String.h>
#include <TextControl.h>
#include <TextView.h>
#include <Window.h>


namespace BPrivate {


_BTextInput_::_BTextInput_(BRect frame, BRect textRect, uint32 resizeMask,
	uint32 flags)
	:
	BTextView(frame, "_input_", textRect, resizeMask, flags),
	fPreviousText(NULL),
	fInMouseDown(false),
	fMasked(false),
    fMaskChar('*')
{
	MakeResizable(true);
}


_BTextInput_::_BTextInput_(BMessage* archive)
	:
	BTextView(archive),
	fPreviousText(NULL),
	fInMouseDown(false),
	fMasked(false),
    fMaskChar('*')
{
	MakeResizable(true);
}


_BTextInput_::~_BTextInput_()
{
	free(fPreviousText);
}


BArchivable*
_BTextInput_::Instantiate(BMessage* archive)
{
	if (validate_instantiation(archive, "_BTextInput_"))
		return new _BTextInput_(archive);

	return NULL;
}


status_t
_BTextInput_::Archive(BMessage* data, bool deep) const
{
	return BTextView::Archive(data, true);
}


void
_BTextInput_::MouseDown(BPoint where)
{
	fInMouseDown = true;
	BTextView::MouseDown(where);
	fInMouseDown = false;
}


void
_BTextInput_::FrameResized(float width, float height)
{
	BTextView::FrameResized(width, height);
}


void
_BTextInput_::KeyDown(const char* bytes, int32 numBytes)
{
	switch (*bytes) {
		case B_ENTER:
		{
			if (!TextControl()->IsEnabled())
				break;

			//if (fPreviousText == NULL || strcmp(Text(), fPreviousText) != 0) {
			if (fPreviousText == NULL || strcmp(RealText(), fPreviousText) != 0) {
				TextControl()->Invoke();
				free(fPreviousText);
				fPreviousText = strdup(RealText());
			}

			SelectAll();
			break;
		}

		case B_TAB:
			BView::KeyDown(bytes, numBytes);
			break;

		default:
			BTextView::KeyDown(bytes, numBytes);
			break;
	}
}

void
_BTextInput_::MakeFocus(bool state)
{
    if (state == IsFocus())
        return;

    BTextView::MakeFocus(state);

    if (state) {
        SetInitialText();
        if (!fInMouseDown)
            SelectAll();
    } else {
        // CORREZIONE: Confronta il testo REALE, non gli asterischi
        if (fPreviousText == NULL || strcmp(RealText(), fPreviousText) != 0)
            TextControl()->Invoke();

        free(fPreviousText);
        fPreviousText = NULL;
    }

    if (Window() != NULL) {
        if (BTextControl* parent = dynamic_cast<BTextControl*>(Parent())) {
            BRect frame = Frame();
            float margin = text_control_frame_margin();
            frame.InsetBy(-margin, -margin);
            parent->Invalidate(frame);
        }
    }
}

BSize
_BTextInput_::MinSize()
{
	BSize min;
	min.height = ceilf(LineHeight(0) + 2.0);
	// we always add at least one pixel vertical inset top/bottom for
	// the text rect.
	min.width = min.height * 3;

	if (ui_scale() != 1.0f) {
		// the size at 100%, scaled
		float height = ceilf(text_view_line_height_at_100(this) + 2.0);
		min.height = std::max(min.height, scale_layout_size(height));
		min.width = scale_layout_size(height * 3);
	}

	return BLayoutUtils::ComposeSize(ExplicitMinSize(), min);
}


void
_BTextInput_::SetInitialText()
{
	free(fPreviousText);
	fPreviousText = NULL;

	//if (Text() != NULL)
	//	fPreviousText = strdup(Text());
	const char* textToCopy = fMasked ? fRealText.String() : Text();

    if (textToCopy != NULL)
        fPreviousText = strdup(textToCopy);
}


void
_BTextInput_::Paste(BClipboard* clipboard)
{
	BTextView::Paste(clipboard);
	Invalidate();
}


void
_BTextInput_::InsertText(const char* inText, int32 inLength,
	int32 inOffset, const text_run_array* inRuns)
{
	// Filter all line breaks, note that inText is not terminated.
	if (fMasked) {
		// The view shows one mask character for each character of the
		// real text, so its offsets count characters, not bytes.
		BString text(inText, inLength);
		text.ReplaceAll('\n', ' ');
		text.ReplaceAll('\r', ' ');
		fRealText.Insert(text, fRealText.CountBytes(0, inOffset));

		BString masked;
		masked.Append(fMaskChar, text.CountChars());
		BTextView::InsertText(masked.String(), masked.Length(), inOffset,
			inRuns);
	} else {
    	if (inLength == 1) {
			if (*inText == '\n' || *inText == '\r')
				BTextView::InsertText(" ", 1, inOffset, inRuns);
			else
				BTextView::InsertText(inText, 1, inOffset, inRuns);
		} else {
			BString filteredText(inText, inLength);
			filteredText.ReplaceAll('\n', ' ');
			filteredText.ReplaceAll('\r', ' ');
			BTextView::InsertText(filteredText.String(), inLength, inOffset,
				inRuns);
		}
		fRealText = Text();
    }

	TextControl()->InvokeNotify(TextControl()->ModificationMessage(),
		B_CONTROL_MODIFIED);
}

void
_BTextInput_::SetMasked(bool enable)
{
    if (fMasked == enable)
        return;

    // 1. Prima di cambiare stato, se eravamo in chiaro, salviamo il testo corrente
    if (!fMasked) {
        fRealText = Text();
    }

    fMasked = enable;

	// Inline input replaces what it inserted by its length in bytes, which
	// the masked text does not have: input methods use their own window
	// while the text is masked.
	if (fMasked)
		SetFlags(Flags() & ~B_INPUT_METHOD_AWARE);
	else
		SetFlags(Flags() | B_INPUT_METHOD_AWARE);

    // 2. Blocchiamo temporaneamente l'invio di notifiche di modifica durante la ricostruzione
    // (evita che l'Installer creda che l'utente stia digitando)
    
    // Svuotiamo il buffer grafico visibile di BTextView senza toccare fRealText
    // Usiamo il metodo della classe base per non triggerare la nostra DeleteText
    BTextView::DeleteText(0, TextLength());

    // 3. Ricostruiamo il testo a schermo nel nuovo formato
    if (fMasked) {
        // Generiamo gli asterischi per la lunghezza del testo reale
        BString masked;
        masked.Append(fMaskChar, fRealText.CountChars());
        BTextView::InsertText(masked.String(), masked.Length(), 0, NULL);
    } else {
        // Ripristiniamo il testo in chiaro
        BTextView::InsertText(fRealText.String(), fRealText.Length(), 0, NULL);
    }
}

void
_BTextInput_::DeleteText(int32 fromOffset, int32 toOffset)
{
	if (fMasked) {
		// the offsets count characters, see InsertText()
		fRealText.Remove(fRealText.CountBytes(0, fromOffset),
			fRealText.CountBytes(fromOffset, toOffset - fromOffset));
	}
    
	BTextView::DeleteText(fromOffset, toOffset);
	
	if (!fMasked) {
        fRealText = Text();
    }

	TextControl()->InvokeNotify(TextControl()->ModificationMessage(),
		B_CONTROL_MODIFIED);
}
/*
const char*
_BTextInput_::RealText() const
{
    return fMasked ? fRealText.String() : Text();
}*/


BTextControl*
_BTextInput_::TextControl()
{
	BTextControl* textControl = NULL;
	if (Parent() != NULL)
		textControl = dynamic_cast<BTextControl*>(Parent());

	if (textControl == NULL)
		debugger("_BTextInput_ should have a BTextControl as parent");

	return textControl;
}


/*!	Returns the height BTextView::LineHeight() gives for an empty \a view at
	100%: for the font of its first character at its size divided by the user
	interface scale. Sizes worked out from it, and then scaled with
	scale_layout_size(), are the sizes at 100% scaled.
*/
float
text_view_line_height_at_100(const BTextView* view)
{
	BFont font;
	view->GetFontAndColor(0, &font, NULL);
	font.SetSize(font.Size() / ui_scale());

	font_height fontHeight;
	font.GetHeight(&fontHeight);
	return ceilf(fontHeight.ascent + fontHeight.descent) + 1;
}


/*!	Scales \a size, a width or height at 100% as a layout uses it, that is
	one pixel less than the pixels it covers, so that the pixels are scaled.
*/
float
scale_layout_size(float size)
{
	return roundf((size + 1) * ui_scale()) - 1;
}


}	// namespace BPrivate

