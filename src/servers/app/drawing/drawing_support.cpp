#include "drawing_support.h"

#include <Rect.h>

void
align_rect_to_pixels(BRect* rect)
{
	// round the rect with the least amount of distortion
	rect->OffsetTo(round_to_pixel(rect->left), round_to_pixel(rect->top));
	rect->right = round_to_pixel(rect->right);
	rect->bottom = round_to_pixel(rect->bottom);
}

