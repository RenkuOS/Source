/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Pure, header-only C++98 workspace slide geometry solver shared by
 * app_server (Compositor / Desktop) and host unit tests.
 */
#ifndef _RENKU_WORKSPACE_SLIDE_SOLVER_H
#define _RENKU_WORKSPACE_SLIDE_SOLVER_H


#include <math.h>
#include <stdint.h>


namespace BPrivate {

struct WorkspaceSlideFrame {
	int32_t	fromOffsetX;
	int32_t	fromOffsetY;
	int32_t	toOffsetX;
	int32_t	toOffsetY;
	float	progress;
	bool	finished;
};

struct WorkspaceSpan {
	int32_t	dstStart;
	int32_t	srcStart;
	int32_t	count;
};

struct WorkspaceSlideDirection {
	int32_t	dirX;
	int32_t	dirY;
};


class WorkspaceSlideSolver {
public:
	enum {
		kSlideDurationUs = 280000,
		kGutterPixels = 24
	};

	/*! Computes unit slide direction (dirX, dirY) for moving from
		\a fromIndex to \a toIndex. +1 means incoming glides in from right/bottom
		while outgoing exits left/top.
	*/
	static WorkspaceSlideDirection ComputeSlideDirection(int32_t columns,
		int32_t rows, int32_t fromIndex, int32_t toIndex)
	{
		(void)rows;
		WorkspaceSlideDirection d;
		d.dirX = 1;
		d.dirY = 0;
		if (fromIndex == toIndex || columns <= 0)
			return d;

		int32_t fromCol = fromIndex % columns;
		int32_t fromRow = fromIndex / columns;
		int32_t toCol = toIndex % columns;
		int32_t toRow = toIndex / columns;

		if (fromCol == toCol && fromRow != toRow) {
			d.dirX = 0;
			d.dirY = (toRow > fromRow) ? 1 : -1;
		} else {
			d.dirX = (toIndex > fromIndex) ? 1 : -1;
			d.dirY = 0;
		}
		return d;
	}

	/*! Evaluates macOS EaseOutQuint horizontal/vertical workspace slide frame. */
	static WorkspaceSlideFrame EvaluateSlide(int64_t elapsedUs,
		int32_t screenW, int32_t screenH, int32_t dirX, int32_t dirY)
	{
		WorkspaceSlideFrame f;
		if (elapsedUs < 0)
			elapsedUs = 0;

		if (elapsedUs >= kSlideDurationUs) {
			f.progress = 1.0f;
			f.finished = true;
			f.fromOffsetX = -dirX * (screenW + kGutterPixels);
			f.fromOffsetY = -dirY * (screenH + kGutterPixels);
			f.toOffsetX = 0;
			f.toOffsetY = 0;
			return f;
		}

		float u = (float)elapsedUs / (float)kSlideDurationUs;
		float inv = 1.0f - u;
		float eased = 1.0f - (inv * inv * inv * inv * inv);

		int32_t spanX = screenW + kGutterPixels;
		int32_t spanY = screenH + kGutterPixels;
		int32_t travelX = (int32_t)floorf(eased * (float)spanX + 0.5f);
		int32_t travelY = (int32_t)floorf(eased * (float)spanY + 0.5f);

		f.progress = eased;
		f.finished = false;
		f.fromOffsetX = -dirX * travelX;
		f.fromOffsetY = -dirY * travelY;
		f.toOffsetX = dirX * (spanX - travelX);
		f.toOffsetY = dirY * (spanY - travelY);
		return f;
	}

	/*! Computes clipped 1D copy span when placing a source image of length
		\a srcLen at \a offset inside a destination of length \a dstLen.
	*/
	static WorkspaceSpan ClipSpan(int32_t dstLen, int32_t srcLen,
		int32_t offset)
	{
		WorkspaceSpan s;
		s.dstStart = 0;
		s.srcStart = 0;
		s.count = 0;
		if (dstLen <= 0 || srcLen <= 0)
			return s;

		int32_t startDst = offset > 0 ? offset : 0;
		int32_t startSrc = offset < 0 ? -offset : 0;
		int32_t endDst = offset + srcLen;
		if (endDst > dstLen)
			endDst = dstLen;
		if (endDst <= startDst || startSrc >= srcLen)
			return s;

		int32_t count = endDst - startDst;
		if (startSrc + count > srcLen)
			count = srcLen - startSrc;
		if (count <= 0)
			return s;

		s.dstStart = startDst;
		s.srcStart = startSrc;
		s.count = count;
		return s;
	}
};

} // namespace BPrivate


#endif // _RENKU_WORKSPACE_SLIDE_SOLVER_H
