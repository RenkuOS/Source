/*
 * Copyright 2002-2009 Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Jerome Duval, jerome.duval@free.fr
 */


#include "ImageFilePanel.h"

#include <Bitmap.h>
#include <Catalog.h>
#include <Locale.h>
#include <NodeInfo.h>
#include <String.h>
#include <StringView.h>
#include <TranslationUtils.h>
#include <Window.h>

#include <math.h>


#undef B_TRANSLATION_CONTEXT
#define B_TRANSLATION_CONTEXT "Image Filepanel"


// the room the preview takes below the list, at 100%
static const float kPreviewHeight = 70;


static float
scaled(float size)
{
	return roundf(size * ui_scale());
}


//	#pragma mark - PreviewView


/*!	Shows the selected image, and places itself and the labels next to it
	at the bottom of the panel, at their 100% sizes scaled, also after a
	change of the scale.
*/
class PreviewView : public BView {
public:
								PreviewView(BStringView* resolutionView,
									BStringView* imageTypeView);
	virtual						~PreviewView();

	virtual	void				MessageReceived(BMessage* message);

			void				Place();
			void				SetImage(BBitmap* bitmap);

private:
			void				_UpdateViewBitmap();

private:
			BStringView*		fResolutionView;
			BStringView*		fImageTypeView;
			BBitmap*			fBitmap;
};


PreviewView::PreviewView(BStringView* resolutionView,
	BStringView* imageTypeView)
	:
	BView(BRect(0, 0, 0, 0), "ImageView", B_FOLLOW_LEFT | B_FOLLOW_BOTTOM,
		B_SUBPIXEL_PRECISE),
	fResolutionView(resolutionView),
	fImageTypeView(imageTypeView),
	fBitmap(NULL)
{
}


PreviewView::~PreviewView()
{
	delete fBitmap;
}


void
PreviewView::MessageReceived(BMessage* message)
{
	if (message->what == B_FONTS_UPDATED)
		Place();

	BView::MessageReceived(message);
}


/*!	Places the views by the bottom of the parent as it is now; they follow
	it when the window takes its size.
*/
void
PreviewView::Place()
{
	BView* parent = Parent();
	if (parent == NULL)
		return;

	BRect bounds = parent->Bounds();
	MoveTo(bounds.left + scaled(15), bounds.bottom - scaled(94));
	ResizeTo(scaled(122) - scaled(15), scaled(94) - scaled(15));

	BRect rect(bounds.left + scaled(132), bounds.bottom - scaled(85),
		bounds.right, bounds.bottom - scaled(65));
	fResolutionView->MoveTo(rect.LeftTop());
	fResolutionView->ResizeTo(rect.Size());

	rect.OffsetBy(0, -scaled(16));
	fImageTypeView->MoveTo(rect.LeftTop());
	fImageTypeView->ResizeTo(rect.Size());

	_UpdateViewBitmap();
}


/*!	Shows \a bitmap, which the view takes, or nothing if it is \c NULL.
*/
void
PreviewView::SetImage(BBitmap* bitmap)
{
	delete fBitmap;
	fBitmap = bitmap;
	_UpdateViewBitmap();
}


void
PreviewView::_UpdateViewBitmap()
{
	ClearViewBitmap();

	if (fBitmap != NULL) {
		BRect dest(Bounds());
		if (fBitmap->Bounds().Width() > fBitmap->Bounds().Height()) {
			dest.InsetBy(0, (dest.Height() + 1
				- ((fBitmap->Bounds().Height() + 1)
				/ (fBitmap->Bounds().Width() + 1)
				* (dest.Width() + 1))) / 2);
		} else {
			dest.InsetBy((dest.Width() + 1
				- ((fBitmap->Bounds().Width() + 1)
				/ (fBitmap->Bounds().Height() + 1)
				* (dest.Height() + 1))) / 2, 0);
		}
		SetViewBitmap(fBitmap, fBitmap->Bounds(), dest,
			B_FOLLOW_LEFT | B_FOLLOW_TOP, 0);
	}

	Invalidate();
}


//	#pragma mark - ImageFilePanel


ImageFilePanel::ImageFilePanel(file_panel_mode mode, BMessenger* target,
	const entry_ref* startDirectory, uint32 nodeFlavors,
	bool allowMultipleSelection, BMessage* message, BRefFilter* filter,
	bool modal, bool hideWhenDone)
	:
	BFilePanel(mode, target, startDirectory, nodeFlavors,
		allowMultipleSelection, message, filter, modal, hideWhenDone),
	fImageView(NULL),
	fResolutionView(NULL),
	fImageTypeView(NULL)
{
}


ImageFilePanel::~ImageFilePanel()
{
	if (RefFilter())
		delete RefFilter();
}


void
ImageFilePanel::Show()
{
	if (fImageView == NULL) {
		Window()->Lock();
		BView* background = Window()->ChildAt(0);
		uint32 poseViewResizingMode
			= background->FindView("PoseView")->ResizingMode();
		uint32 countVwResizingMode
			= background->FindView("CountVw")->ResizingMode();
		uint32 vScrollBarResizingMode
			= background->FindView("VScrollBar")->ResizingMode();
		uint32 hScrollBarResizingMode
			= background->FindView("HScrollBar")->ResizingMode();

		background->FindView("PoseView")
			->SetResizingMode(B_FOLLOW_LEFT | B_FOLLOW_TOP);
		background->FindView("CountVw")
			->SetResizingMode(B_FOLLOW_LEFT | B_FOLLOW_TOP);
		background->FindView("VScrollBar")
			->SetResizingMode(B_FOLLOW_LEFT | B_FOLLOW_TOP);
		background->FindView("HScrollBar")
			->SetResizingMode(B_FOLLOW_LEFT | B_FOLLOW_TOP);
		Window()->ResizeBy(0, scaled(kPreviewHeight));
		background->FindView("PoseView")->SetResizingMode(poseViewResizingMode);
		background->FindView("CountVw")->SetResizingMode(countVwResizingMode);
		background->FindView("VScrollBar")
			->SetResizingMode(vScrollBarResizingMode);
		background->FindView("HScrollBar")
			->SetResizingMode(hScrollBarResizingMode);

		fResolutionView = new BStringView(BRect(0, 0, 0, 0), "ResolutionView",
			NULL, B_FOLLOW_LEFT | B_FOLLOW_BOTTOM);
		background->AddChild(fResolutionView);

		fImageTypeView = new BStringView(BRect(0, 0, 0, 0), "ImageTypeView",
			NULL, B_FOLLOW_LEFT | B_FOLLOW_BOTTOM);
		background->AddChild(fImageTypeView);

		fImageView = new PreviewView(fResolutionView, fImageTypeView);
		fImageView->SetViewColor(background->ViewColor());
		background->AddChild(fImageView);
		fImageView->Place();

		Window()->Unlock();
	}

	BFilePanel::Show();
}


void
ImageFilePanel::SelectionChanged()
{
	entry_ref ref;
	Rewind();

	if (GetNextSelectedRef(&ref) == B_OK) {
		BEntry entry(&ref);
		BNode node(&ref);
		fImageView->SetImage(NULL);

		if (node.IsFile()) {
			BBitmap* bitmap = BTranslationUtils::GetBitmap(&ref);

			if (bitmap != NULL) {
				BString resolution;
				resolution << B_TRANSLATE("Resolution: ")
					<< (int)(bitmap->Bounds().Width() + 1)
					<< "x" << (int)(bitmap->Bounds().Height() + 1);
				fResolutionView->SetText(resolution.String());
				fImageView->SetImage(bitmap);

				BNodeInfo nodeInfo(&node);
				char type[B_MIME_TYPE_LENGTH];
				if (nodeInfo.GetType(type) == B_OK) {
					BMimeType mimeType(type);
					mimeType.GetShortDescription(type);
					// if this fails, the MIME type will be displayed
					fImageTypeView->SetText(type);
				} else {
					BMimeType refType;
					if (BMimeType::GuessMimeType(&ref, &refType) == B_OK) {
						refType.GetShortDescription(type);
						// if this fails, the MIME type will be displayed
						fImageTypeView->SetText(type);
					} else
						fImageTypeView->SetText("");
				}
			}
		} else {
			fResolutionView->SetText("");
			fImageTypeView->SetText("");
		}
		fImageView->Invalidate();
		fResolutionView->Invalidate();
	}

	BFilePanel::SelectionChanged();
}


//	#pragma mark - ImageFilter


ImageFilter::ImageFilter(bool filtering)
	:
	fImageFiltering(filtering)
{
}


bool
ImageFilter::Filter(const entry_ref* ref, BNode* node,
	struct stat_beos* stat, const char* filetype)
{
	bool isDirectory = node->IsDirectory();
	if (!fImageFiltering || isDirectory)
		return isDirectory;

	BMimeType imageType("image");
	BMimeType refType;
	if (BMimeType::GuessMimeType(ref, &refType) == B_OK)
		return imageType.Contains(&refType);

	return false;
}
