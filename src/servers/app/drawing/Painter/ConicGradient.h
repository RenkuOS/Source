/*
 * Copyright 2026 RenkuOS contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef CONIC_GRADIENT_H
#define CONIC_GRADIENT_H


#include <math.h>

#include <agg_basics.h>


/*!	AGG gradient function for BGradientConic: the colors make one full turn
	around the center, counterclockwise from the positive x axis.
	agg::gradient_conic makes half a turn and mirrors it; icons rely on that.
*/
struct ConicGradient {
	/*!	Returns 0 to \a d - 1. The turn is never complete, since the smallest
		angle between two int positions is far above the precision of a double.
	*/
	static int calculate(int x, int y, int d)
	{
		// y points down
		double angle = atan2(-(double)y, (double)x);
		if (angle < 0)
			angle += 2 * agg::pi;
		return (int)(angle * d / (2 * agg::pi));
	}
};


#endif // CONIC_GRADIENT_H
