/*
 * Copyright 2015 Julian Harnath <julian.harnath@rwth-aachen.de>
 * All rights reserved. Distributed under the terms of the MIT license.
 */
#ifndef LAYER_H
#define LAYER_H


#include "ServerPicture.h"

#include "IntPoint.h"


class AlphaMask;
class Canvas;
class DrawState;
class UtilityBitmap;


class Layer : public ServerPicture {
public:
								Layer(uint8 opacity);
	virtual						~Layer();

			void				PushLayer(Layer* layer);
			Layer*				PopLayer();

			// The state to draw the outermost layer from. Those nested in it are
			// drawn in the state it has reached when they begin.
			void				SetBeginState(const DrawState* state);

			// The drawing mode the client has set when it begins and ends the
			// layer. It stays in effect after the layer if it was changed.
			void				SetBeginDrawingMode(drawing_mode mode)
									{ fBeginDrawingMode = mode; }
			void				SetEndDrawingMode(drawing_mode mode)
									{ fEndDrawingMode = mode; }

			UtilityBitmap*		RenderToBitmap(Canvas* canvas);

			IntPoint			LeftTopOffset() const;
			uint8				Opacity() const;

private:
			UtilityBitmap*		_RenderToBitmap(Canvas* canvas);
			BRect				_DetermineBoundingBox(Canvas* canvas);
			UtilityBitmap*		_AllocateBitmap(const BRect& bounds);

private:
			uint8				fOpacity;
			ObjectDeleter<DrawState>
								fBeginState;
			drawing_mode		fBeginDrawingMode;
			drawing_mode		fEndDrawingMode;
			IntPoint			fLeftTopOffset;
};


#endif // LAYER_H
