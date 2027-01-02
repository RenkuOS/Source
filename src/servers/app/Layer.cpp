/*
 * Copyright 2015 Julian Harnath <julian.harnath@rwth-aachen.de>
 * All rights reserved. Distributed under the terms of the MIT license.
 */
#include "Layer.h"

#include "AlphaMask.h"
#include "BitmapHWInterface.h"
#include "DrawingEngine.h"
#include "DrawState.h"
#include "IntRect.h"
#include "PictureBoundingBoxPlayer.h"
#include "ServerBitmap.h"
#include "View.h"


class LayerCanvas : public Canvas {
public:
	LayerCanvas(DrawingEngine* drawingEngine, DrawState* drawState,
		BRect bitmapBounds)
		:
		Canvas(),
		fDrawingEngine(drawingEngine),
		fBitmapBounds(bitmapBounds)
	{
		fDrawState.SetTo(drawState);
	}

	virtual DrawingEngine* GetDrawingEngine() const
	{
		return fDrawingEngine;
	}

	virtual ServerPicture* GetPicture(int32 token) const
	{
		return NULL;
	}

	virtual void RebuildClipping(bool)
	{
	}

	virtual void ResyncDrawState()
	{
		// Transforms are relative to the origin, as in a view.
		BPoint origin(0, 0);
		PenToScreenTransform().Apply(&origin);
		fDrawingEngine->SetDrawState(fDrawState.Get(), (int32)origin.x,
			(int32)origin.y);
	}

	virtual void UpdateCurrentDrawingRegion()
	{
		bool hasDrawStateClipping = fDrawState->GetCombinedClippingRegion(
			&fCurrentDrawingRegion);

		BRegion bitmapRegion(fBitmapBounds);
		if (hasDrawStateClipping)
			fCurrentDrawingRegion.IntersectWith(&bitmapRegion);
		else
			fCurrentDrawingRegion = bitmapRegion;

		fDrawingEngine->ConstrainClippingRegion(&fCurrentDrawingRegion);
	}

	virtual	IntRect Bounds() const
	{
		return fBitmapBounds;
	}

protected:
	virtual void _LocalToScreenTransform(SimpleTransform&) const
	{
	}

	virtual void _ScreenToLocalTransform(SimpleTransform&) const
	{
	}

private:
	DrawingEngine*	fDrawingEngine;
	BRegion			fCurrentDrawingRegion;
	BRect			fBitmapBounds;
};


Layer::Layer(uint8 opacity, ServerPicture* contents)
	:
	fContents(contents, false),
	fOpacity(opacity),
	fBeginDrawingMode(B_OP_COPY),
	fEndDrawingMode(B_OP_COPY),
	fLeftTopOffset(0, 0)
{
}


Layer::~Layer()
{
	// Release the layers and pictures this one was begun in, if it was never
	// ended. A client that forgets EndLayer() can pile up any number of them, so
	// this must not recurse.
	BReference<ServerPicture> picture(PopPicture(), true);
	while (picture != NULL) {
		picture->SetOwner(NULL);
		picture.SetTo(picture->PopPicture(), true);
	}
}


void
Layer::SetBeginState(const DrawState* state)
{
	fBeginState.SetTo(state->CloneStack());
}


UtilityBitmap*
Layer::RenderToBitmap(Canvas* canvas)
{
	if (!fBeginState.IsSet())
		return _RenderToBitmap(canvas);

	// While the layer was recorded, most changes were also made to the state of
	// the canvas, which is what the client expects after the layer. Play it in
	// the state it began with instead, but for what cannot be recorded.
	DrawState* const state = canvas->DetachDrawState();
	fBeginState->SetFont(state->Font(), B_FONT_FALSE_BOLD_WIDTH);
	fBeginState->SetForceFontAliasing(state->ForceFontAliasing());
	fBeginState->SetSubPixelPrecise(state->SubPixelPrecise());

	const BReference<AlphaMask> mask(fBeginState->GetAlphaMask());
		// the layer might pop the state that owns it
	canvas->SetDrawState(fBeginState.Detach());

	UtilityBitmap* const bitmap = _RenderToBitmap(canvas);

	const ObjectDeleter<DrawState> playedState(canvas->DetachDrawState());
	canvas->SetDrawState(state);
	if (state->TakeOverPlayed(playedState.Get()))
		canvas->RebuildClipping(false);

	return bitmap;
}


UtilityBitmap*
Layer::_RenderToBitmap(Canvas* canvas)
{
	BRect boundingBox = _DetermineBoundingBox(canvas);
	if (!boundingBox.IsValid())
		return NULL;

	fLeftTopOffset = boundingBox.LeftTop();

	// The layer is drawn with the modes set below. The client doesn't know about
	// them: afterwards, restore the ones it expects.
	const DrawState* const oldState = canvas->CurrentState();
	const bool modeLocked = oldState->IsDrawingModeLocked();
	const drawing_mode drawingMode
		= !modeLocked && fEndDrawingMode != fBeginDrawingMode
			? fEndDrawingMode : oldState->GetDrawingMode();
	const source_alpha alphaSrcMode = oldState->AlphaSrcMode();
	const alpha_function alphaFncMode = oldState->AlphaFncMode();

	BReference<UtilityBitmap> layerBitmap(_AllocateBitmap(boundingBox), true);
	if (layerBitmap == NULL)
		return NULL;

	BitmapHWInterface layerInterface(layerBitmap);
	ObjectDeleter<DrawingEngine> const layerEngine(layerInterface.CreateDrawingEngine());
	if (!layerEngine.IsSet())
		return NULL;

	layerEngine->SetRendererOffset(boundingBox.left, boundingBox.top);
		// Drawing commands of the layer's picture use coordinates in the
		// coordinate space of the underlying canvas. The coordinate origin
		// of the layer bitmap is at boundingBox.LeftTop(). So all the drawing
		// from the picture needs to be offset to be moved into the bitmap.
		// We use a low-level offsetting via the AGG renderer here because the
		// offset needs to be processed independently, after all other
		// transforms, even after the BAffineTransforms (which are processed in
		// Painter), to prevent this origin from being further transformed by
		// e.g. scaling.
	layerEngine->SetTransparentTarget(true);

	LayerCanvas layerCanvas(layerEngine.Get(), canvas->DetachDrawState(), boundingBox);

	AlphaMask* const mask = layerCanvas.GetAlphaMask();
	IntPoint oldOffset;
	if (mask != NULL) {
		// Move alpha mask to bitmap origin
		oldOffset = mask->SetCanvasGeometry(IntPoint(0, 0), boundingBox);
	}

	layerCanvas.CurrentState()->SetDrawingMode(B_OP_ALPHA);
	layerCanvas.CurrentState()->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_COMPOSITE);
	if (fOpacity != 255)
		layerCanvas.CurrentState()->SetDrawingModeLocked(true);

	layerCanvas.ResyncDrawState();
		// Apply state to the new drawing engine of the layer canvas

	if (layerEngine->LockParallelAccess()) {
		layerCanvas.UpdateCurrentDrawingRegion();

		// Draw recorded picture into bitmap
		(fContents != NULL ? fContents.Get() : this)->Play(&layerCanvas);
		layerEngine->UnlockParallelAccess();
	}

	if (mask != NULL) {
		// Move alpha mask back to its old position
		// Note: this needs to be adapted if setting alpha masks is
		// implemented as BPicture command (the mask now might be a different
		// one than before).
		layerCanvas.CurrentState()->CombinedTransform().Apply(oldOffset);
		mask->SetCanvasGeometry(oldOffset, boundingBox);
		layerCanvas.ResyncDrawState();
	}

	canvas->SetDrawState(layerCanvas.DetachDrawState());
		// Update state in canvas (the top-of-stack state could be a different
		// state instance now, if the picture commands contained push/pop
		// commands)

	DrawState* const newState = canvas->CurrentState();
	newState->SetDrawingModeLocked(false);
	newState->SetDrawingMode(drawingMode);
	newState->SetBlendingMode(alphaSrcMode, alphaFncMode);
	newState->SetDrawingModeLocked(modeLocked);

	return layerBitmap.Detach();
}


IntPoint
Layer::LeftTopOffset() const
{
	return fLeftTopOffset;
}


uint8
Layer::Opacity() const
{
	return fOpacity;
}


BRect
Layer::_DetermineBoundingBox(Canvas* canvas)
{
	BRect boundingBox;
	PictureBoundingBoxPlayer::Play(fContents != NULL ? fContents.Get() : this,
		canvas->CurrentState(), &boundingBox);

	if (!boundingBox.IsValid())
		return boundingBox;

	// Round up and add an additional 2 pixels on the bottom/right to
	// compensate for the various types of rounding used in Painter.
	boundingBox.left = floorf(boundingBox.left);
	boundingBox.right = ceilf(boundingBox.right) + 2;
	boundingBox.top = floorf(boundingBox.top);
	boundingBox.bottom = ceilf(boundingBox.bottom) + 2;

	const BRect canvasBounds = canvas->Bounds();
	boundingBox = boundingBox & canvasBounds;
	if (!boundingBox.IsValid()) {
		// Nothing of it shows, but it must still be played for its nested
		// layers and the changes it makes to the state.
		boundingBox.Set(canvasBounds.left, canvasBounds.top,
			canvasBounds.left, canvasBounds.top);
	}

	return boundingBox;
}


UtilityBitmap*
Layer::_AllocateBitmap(const BRect& bounds)
{
	BReference<UtilityBitmap> layerBitmap(new(std::nothrow) UtilityBitmap(bounds,
		B_RGBA32, 0), true);
	if (layerBitmap == NULL)
		return NULL;
	if (!layerBitmap->IsValid())
		return NULL;

	memset(layerBitmap->Bits(), 0, layerBitmap->BitsLength());

	return layerBitmap.Detach();
}
