/*
 * Copyright 2004-2020, Haiku, Inc.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Adrien Destugues, pulkomandy@pulkomandy.tk
 *		Michael Wilber
 */


#include "IconView.h"

#include <new>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ControlLook.h>
#include <Entry.h>
#include <IconUtils.h>
#include <Node.h>
#include <NodeInfo.h>


using std::nothrow;


IconView::IconView(icon_size iconSize)
	:
	BView("IconView", B_WILL_DRAW),
	fIconSize(iconSize),
	fIconBitmap(NULL),
	fDrawIcon(false),
	fIconData(NULL),
	fIconDataSize(0)
{
	SetViewUIColor(B_PANEL_BACKGROUND_COLOR);
}


IconView::~IconView()
{
	delete fIconBitmap;
	fIconBitmap = NULL;
	free(fIconData);
}


status_t
IconView::SetIcon(const BPath& path, icon_size iconSize)
{
	fDrawIcon = false;

	// kept to draw the icon again at another scale
	if (&path != &fIconPath)
		fIconPath = path;
	free(fIconData);
	fIconData = NULL;
	fIconDataSize = 0;

	status_t status = _AllocateBitmap(iconSize);
	if (status != B_OK)
		return status;

	BEntry entry(path.Path());
	BNode node(&entry);
	BNodeInfo info(&node);

	status = info.GetTrackerIcon(fIconBitmap,
		(icon_size)fIconBitmap->Bounds().IntegerWidth());
	if (status != B_OK)
		return status;

	if (!fIconBitmap->IsValid())
		return fIconBitmap->InitCheck();

	_SetSize();

	fDrawIcon = true;
	Invalidate();
	return B_OK;
}


status_t
IconView::SetIcon(const uint8_t* data, size_t size, icon_size iconSize)
{
	fDrawIcon = false;

	// kept to draw the icon again at another scale
	if (data != fIconData) {
		uint8* copy = (uint8*)malloc(size);
		if (copy == NULL)
			return B_NO_MEMORY;
		memcpy(copy, data, size);
		free(fIconData);
		fIconData = copy;
		fIconDataSize = size;
	}
	fIconPath.Unset();

	status_t status = _AllocateBitmap(iconSize);
	if (status != B_OK)
		return status;

	status = BIconUtils::GetVectorIcon(data, size, fIconBitmap);
	if (status != B_OK)
		return status;

	if (!fIconBitmap->IsValid())
		return fIconBitmap->InitCheck();

	_SetSize();

	fDrawIcon = true;
	Invalidate();
	return B_OK;
}


status_t
IconView::SetIcon(const BBitmap* icon)
{
	if (icon == NULL) {
		fDrawIcon = false;
		return B_OK;
	}

	free(fIconData);
	fIconData = NULL;
	fIconDataSize = 0;
	fIconPath.Unset();

	delete fIconBitmap;
	fIconBitmap = new BBitmap(icon);
	if (fIconBitmap == NULL)
		return B_NO_MEMORY;

	status_t status = fIconBitmap->InitCheck();
	if (status != B_OK)
		return status;

	fIconSize = (icon_size)-1;
	_SetSize();

	fDrawIcon = true;
	Invalidate();
	return B_OK;
}


void
IconView::DrawIcon(bool draw)
{
	if (draw == fDrawIcon)
		return;

	fDrawIcon = draw;
	Invalidate();
}


void
IconView::Draw(BRect area)
{
	if (fDrawIcon && fIconBitmap != NULL) {
		SetDrawingMode(B_OP_ALPHA);
		SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
		DrawBitmap(fIconBitmap);
		SetDrawingMode(B_OP_COPY);
	} else
		BView::Draw(area);
}


void
IconView::MessageReceived(BMessage* message)
{
	if (message->what == B_FONTS_UPDATED && fIconSize != (icon_size)-1
		&& fIconBitmap != NULL && fIconBitmap->Bounds().Size()
			!= be_control_look->ComposeIconSize(fIconSize)) {
		// the icon size follows the user interface scale: draw it again
		// from where it came from, shown or hidden as it was
		bool drawIcon = fDrawIcon;
		status_t status = B_ERROR;
		if (fIconData != NULL)
			status = SetIcon(fIconData, fIconDataSize, fIconSize);
		else if (fIconPath.InitCheck() == B_OK)
			status = SetIcon(fIconPath, fIconSize);
		if (status == B_OK)
			fDrawIcon = drawIcon;
	}

	BView::MessageReceived(message);
}


status_t
IconView::InitCheck() const
{
	if (fIconBitmap == NULL)
		return B_NO_MEMORY;

	return fIconBitmap->InitCheck();
}


status_t
IconView::_AllocateBitmap(icon_size iconSize)
{
	// The size of an icon size follows the user interface scale.
	BSize size = be_control_look->ComposeIconSize(iconSize);
	if (fIconBitmap == NULL || fIconBitmap->Bounds().Size() != size) {
		BBitmap* bitmap = new(nothrow) BBitmap(BRect(BPoint(0, 0), size),
			B_RGBA32);
		if (bitmap == NULL)
			return B_NO_MEMORY;

		delete fIconBitmap;
		fIconBitmap = bitmap;
	}
	fIconSize = iconSize;

	return fIconBitmap->InitCheck();
}


void
IconView::_SetSize()
{
	SetExplicitMinSize(fIconBitmap->Bounds().Size());
	SetExplicitMaxSize(fIconBitmap->Bounds().Size());
	SetExplicitPreferredSize(fIconBitmap->Bounds().Size());
}
