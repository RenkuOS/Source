/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Pure, header-only C++98 window snapping geometry solver shared by
 * app_server (DefaultWindowBehaviour / Desktop) and host unit tests.
 */
#ifndef _RENKU_SNAP_ZONE_SOLVER_H
#define _RENKU_SNAP_ZONE_SOLVER_H


#include <math.h>


namespace BPrivate {

struct SnapRect {
	float	left;
	float	top;
	float	right;
	float	bottom;

	float Width() const { return right - left; }
	float Height() const { return bottom - top; }
	bool IsValid() const { return right >= left && bottom >= top; }
};

struct SnapDecorInsets {
	float	left;
	float	top;		// includes border + tab height
	float	right;
	float	bottom;
};

struct SnapSizeLimits {
	float	minWidth;
	float	maxWidth;
	float	minHeight;
	float	maxHeight;
};

enum SnapZone {
	kSnapNone = 0,
	kSnapLeft = 1,
	kSnapRight = 2,
	kSnapMaximize = 3,
	kSnapTopLeft = 4,
	kSnapTopRight = 5,
	kSnapBottomLeft = 6,
	kSnapBottomRight = 7,
	kSnapCenter = 8
};


class SnapZoneSolver {
public:
	static SnapRect ComputeUsableWorkArea(const SnapRect& screenFrame,
		bool hasDeskbar, const SnapRect& deskbarFrame)
	{
		SnapRect work = screenFrame;
		if (!hasDeskbar || !deskbarFrame.IsValid() || !screenFrame.IsValid())
			return work;

		const float sw = screenFrame.Width();
		const float sh = screenFrame.Height();
		const float dw = deskbarFrame.Width();
		const float dh = deskbarFrame.Height();
		if (sw <= 0.0f || sh <= 0.0f)
			return work;

		// Full-width horizontal Deskbar (bottom or top)
		if (dw >= sw * 0.5f && dh < sh * 0.25f) {
			if (deskbarFrame.bottom >= screenFrame.bottom - 4.0f
				&& deskbarFrame.top > screenFrame.top + sh * 0.5f) {
				work.bottom = deskbarFrame.top - 1.0f;
			} else if (deskbarFrame.top <= screenFrame.top + 4.0f
				&& deskbarFrame.bottom < screenFrame.bottom - sh * 0.5f) {
				work.top = deskbarFrame.bottom + 1.0f;
			}
		} else if (dw < sw * 0.35f) {
			// Vertical Deskbar (right or left)
			if (deskbarFrame.right >= screenFrame.right - 4.0f
				&& deskbarFrame.left > screenFrame.left + sw * 0.5f) {
				work.right = deskbarFrame.left - 1.0f;
			} else if (deskbarFrame.left <= screenFrame.left + 4.0f
				&& deskbarFrame.right < screenFrame.right - sw * 0.5f) {
				work.left = deskbarFrame.right + 1.0f;
			}
		}

		if (work.Width() < 160.0f || work.Height() < 120.0f)
			return screenFrame;
		return work;
	}

	static SnapZone DetectDragZone(float pointerX, float pointerY,
		const SnapRect& screenFrame, float edgeThreshold = 14.0f,
		float cornerBand = 96.0f)
	{
		if (!screenFrame.IsValid())
			return kSnapNone;

		const bool nearLeft = pointerX <= screenFrame.left + edgeThreshold;
		const bool nearRight = pointerX >= screenFrame.right - edgeThreshold;
		const bool nearTop = pointerY <= screenFrame.top + edgeThreshold;
		const bool inTopBand = pointerY <= screenFrame.top + cornerBand;
		const bool inBottomBand = pointerY >= screenFrame.bottom - cornerBand;

		if (nearLeft) {
			if (inTopBand)
				return kSnapTopLeft;
			if (inBottomBand)
				return kSnapBottomLeft;
			return kSnapLeft;
		}
		if (nearRight) {
			if (inTopBand)
				return kSnapTopRight;
			if (inBottomBand)
				return kSnapBottomRight;
			return kSnapRight;
		}
		if (nearTop) {
			if (pointerX <= screenFrame.left + cornerBand)
				return kSnapTopLeft;
			if (pointerX >= screenFrame.right - cornerBand)
				return kSnapTopRight;
			return kSnapMaximize;
		}
		return kSnapNone;
	}

	static SnapRect ComputeSnapOuterRect(SnapZone zone,
		const SnapRect& workArea, float gap = 0.0f)
	{
		SnapRect r = workArea;
		if (!workArea.IsValid() || zone == kSnapNone)
			return r;

		const float g = gap > 0.0f ? gap : 0.0f;
		const float halfGap = floorf(g * 0.5f);
		const float midX = floorf((workArea.left + workArea.right) * 0.5f);
		const float midY = floorf((workArea.top + workArea.bottom) * 0.5f);

		switch (zone) {
			case kSnapLeft:
				r.left = workArea.left + g;
				r.top = workArea.top + g;
				r.right = midX - halfGap;
				r.bottom = workArea.bottom - g;
				break;
			case kSnapRight:
				r.left = midX + 1.0f + halfGap;
				r.top = workArea.top + g;
				r.right = workArea.right - g;
				r.bottom = workArea.bottom - g;
				break;
			case kSnapMaximize:
				r.left = workArea.left + g;
				r.top = workArea.top + g;
				r.right = workArea.right - g;
				r.bottom = workArea.bottom - g;
				break;
			case kSnapTopLeft:
				r.left = workArea.left + g;
				r.top = workArea.top + g;
				r.right = midX - halfGap;
				r.bottom = midY - halfGap;
				break;
			case kSnapTopRight:
				r.left = midX + 1.0f + halfGap;
				r.top = workArea.top + g;
				r.right = workArea.right - g;
				r.bottom = midY - halfGap;
				break;
			case kSnapBottomLeft:
				r.left = workArea.left + g;
				r.top = midY + 1.0f + halfGap;
				r.right = midX - halfGap;
				r.bottom = workArea.bottom - g;
				break;
			case kSnapBottomRight:
				r.left = midX + 1.0f + halfGap;
				r.top = midY + 1.0f + halfGap;
				r.right = workArea.right - g;
				r.bottom = workArea.bottom - g;
				break;
			case kSnapCenter:
			{
				const float cw = floorf(workArea.Width() * 0.72f);
				const float ch = floorf(workArea.Height() * 0.78f);
				r.left = floorf(workArea.left + (workArea.Width() - cw) * 0.5f);
				r.top = floorf(workArea.top + (workArea.Height() - ch) * 0.5f);
				r.right = r.left + cw;
				r.bottom = r.top + ch;
				break;
			}
			default:
				break;
		}
		return r;
	}

	static SnapRect ComputeSnapContentRect(SnapZone zone,
		const SnapRect& workArea, const SnapDecorInsets& insets,
		const SnapSizeLimits& limits, float gap = 0.0f)
	{
		SnapRect outer = ComputeSnapOuterRect(zone, workArea, gap);
		SnapRect content;
		content.left = outer.left + insets.left;
		content.top = outer.top + insets.top;
		content.right = outer.right - insets.right;
		content.bottom = outer.bottom - insets.bottom;

		float w = content.Width();
		float h = content.Height();
		if (limits.minWidth > 0.0f && w < limits.minWidth)
			w = limits.minWidth;
		if (limits.maxWidth > 0.0f && w > limits.maxWidth)
			w = limits.maxWidth;
		if (limits.minHeight > 0.0f && h < limits.minHeight)
			h = limits.minHeight;
		if (limits.maxHeight > 0.0f && h > limits.maxHeight)
			h = limits.maxHeight;

		// Anchor right-side zones to their right edge when clamped narrower
		if (zone == kSnapRight || zone == kSnapTopRight || zone == kSnapBottomRight) {
			content.left = content.right - w;
		} else {
			content.right = content.left + w;
		}
		if (zone == kSnapBottomLeft || zone == kSnapBottomRight) {
			content.top = content.bottom - h;
		} else {
			content.bottom = content.top + h;
		}

		return content;
	}

	static SnapRect ComputeUnsnapContentRect(const SnapRect& currentFrame,
		const SnapRect& preSnapFrame, float pointerX,
		const SnapRect& workArea)
	{
		if (!preSnapFrame.IsValid() || preSnapFrame.Width() <= 0.0f
			|| preSnapFrame.Height() <= 0.0f) {
			return currentFrame;
		}

		const float targetW = preSnapFrame.Width();
		const float targetH = preSnapFrame.Height();
		float left = floorf(pointerX - targetW * 0.5f);
		if (workArea.IsValid()) {
			if (left < workArea.left)
				left = workArea.left;
			if (left + targetW > workArea.right)
				left = workArea.right - targetW;
		}

		SnapRect out;
		out.left = left;
		out.top = currentFrame.top;
		out.right = left + targetW;
		out.bottom = out.top + targetH;
		return out;
	}
};

}	// namespace BPrivate


#endif	// _RENKU_SNAP_ZONE_SOLVER_H
