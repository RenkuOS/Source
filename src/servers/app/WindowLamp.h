/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef WINDOW_LAMP_H
#define WINDOW_LAMP_H


#include <OS.h>
#include <Rect.h>


/*!	A window pouring into a point as it is minimized, like the smoke into a
	magic lamp, or out of it as it is restored.

	The window bends into a funnel whose tip is the point, and then slides
	down it: the edge nearest to the point goes first, and the far edge last.
	The funnel runs up, down, left or right, whichever way the point lies
	from the window.
*/
class WindowLamp {
public:
								WindowLamp();

			// Starts pouring the window with the given frame into the point,
			// when minimizing, or out of it.
			void				SetTo(const BRect& frame, BPoint point,
									bool minimizing, bigtime_t time);

			// The window has moved, or has a new size. Step() has to follow.
			void				SetFrame(const BRect& frame)
									{ SetTo(frame, fPoint, fMinimizing, fStart); }

			// Moves on to the given time. Returns false once it is over.
			bool				Step(bigtime_t time);
			// Moves to the given share of the way into the point, from 0 (the
			// window as it is) to 1 (all of it in the point).
			void				SetProgress(float progress);

			bool				IsMinimizing() const { return fMinimizing; }
			// It is never drawn as it is: it ends where it is or isn't.
			bool				IsFlat() const { return false; }

			// Where the point of the window at the share u, v of its width
			// and height is drawn.
			BPoint				PointAt(float u, float v) const;

	static	const bigtime_t		kDuration = 450000;

private:
			BRect				fFrame;
			BPoint				fPoint;
			bool				fMinimizing;
			bigtime_t			fStart;
			float				fProgress;

			// Along the funnel: whether it runs up or down, from which edge
			// of the window, the window's length, and how far its far edge is
			// from the point
			bool				fVertical;
			float				fDirection;
			float				fFarEdge;
			float				fLength;
			float				fDistance;
};


#endif	// WINDOW_LAMP_H
