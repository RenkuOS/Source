/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 * Pure C++98 window snapping geometry solver (app_server + host tests).
 */
#ifndef _RENKU_SNAP_ZONE_SOLVER_H
#define _RENKU_SNAP_ZONE_SOLVER_H

#include <math.h>

namespace BPrivate {

struct SnapRect {
	float left, top, right, bottom;
	float Width() const { return right - left; }
	float Height() const { return bottom - top; }
	bool IsValid() const { return right >= left && bottom >= top; }
};
struct SnapDecorInsets { float left, top, right, bottom; };
struct SnapSizeLimits { float minWidth, maxWidth, minHeight, maxHeight; };
enum SnapZone {
	kSnapNone = 0, kSnapLeft = 1, kSnapRight = 2, kSnapMaximize = 3,
	kSnapTopLeft = 4, kSnapTopRight = 5, kSnapBottomLeft = 6,
	kSnapBottomRight = 7, kSnapCenter = 8
};
class SnapZoneSolver {
public:
	static SnapRect ProjectBarToScreen(const SnapRect& src,
		const SnapRect& bar, const SnapRect& dst)
	{
		if (!src.IsValid() || !bar.IsValid() || !dst.IsValid()
			|| src.Width() <= 0.0f || src.Height() <= 0.0f)
			return bar;
		const float sw = src.Width(), sh = src.Height();
		const float dw = bar.Width(), dh = bar.Height();
		SnapRect r = bar;
		if (dw >= sw * 0.5f && dh < sh * 0.25f) {
			if (bar.bottom >= src.bottom - 4.0f && bar.top > src.top + sh * 0.5f)
				{ r.left = dst.left; r.top = dst.bottom - dh; r.right = dst.right; r.bottom = dst.bottom; }
			else if (bar.top <= src.top + 4.0f && bar.bottom < src.bottom - sh * 0.5f)
				{ r.left = dst.left; r.top = dst.top; r.right = dst.right; r.bottom = dst.top + dh; }
		} else if (dw < sw * 0.35f) {
			if (bar.right >= src.right - 4.0f && bar.left > src.left + sw * 0.5f)
				{ r.left = dst.right - dw; r.top = dst.top; r.right = dst.right; r.bottom = dst.bottom; }
			else if (bar.left <= src.left + 4.0f && bar.right < src.right - sw * 0.5f)
				{ r.left = dst.left; r.top = dst.top; r.right = dst.left + dw; r.bottom = dst.bottom; }
		}
		return r;
	}

	static SnapRect ComputeUsableWorkArea(const SnapRect& screen,
		bool hasDeskbar, const SnapRect& bar)
	{
		SnapRect work = screen;
		if (!hasDeskbar || !bar.IsValid() || !screen.IsValid())
			return work;
		const float sw = screen.Width(), sh = screen.Height();
		const float dw = bar.Width(), dh = bar.Height();
		if (sw <= 0.0f || sh <= 0.0f)
			return work;
		if (dw >= sw * 0.5f && dh < sh * 0.25f) {
			if (bar.bottom >= screen.bottom - 4.0f && bar.top > screen.top + sh * 0.5f)
				work.bottom = bar.top - 1.0f;
			else if (bar.top <= screen.top + 4.0f && bar.bottom < screen.bottom - sh * 0.5f)
				work.top = bar.bottom + 1.0f;
		} else if (dw < sw * 0.35f) {
			if (bar.right >= screen.right - 4.0f && bar.left > screen.left + sw * 0.5f)
				work.right = bar.left - 1.0f;
			else if (bar.left <= screen.left + 4.0f && bar.right < screen.right - sw * 0.5f)
				work.left = bar.right + 1.0f;
		}
		return (work.Width() < 160.0f || work.Height() < 120.0f) ? screen : work;
	}

	static SnapZone DetectDragZone(float px, float py, const SnapRect& screen,
		float edge = 14.0f, float corner = 96.0f)
	{
		if (!screen.IsValid())
			return kSnapNone;
		const bool topBand = py <= screen.top + corner;
		const bool botBand = py >= screen.bottom - corner;
		if (px <= screen.left + edge)
			return topBand ? kSnapTopLeft : (botBand ? kSnapBottomLeft : kSnapLeft);
		if (px >= screen.right - edge)
			return topBand ? kSnapTopRight : (botBand ? kSnapBottomRight : kSnapRight);
		if (py <= screen.top + edge)
			return px <= screen.left + corner ? kSnapTopLeft
				: (px >= screen.right - corner ? kSnapTopRight : kSnapMaximize);
		return kSnapNone;
	}

	static SnapRect ComputeSnapOuterRect(SnapZone zone,
		const SnapRect& work, float gap = 0.0f)
	{
		SnapRect r = work;
		if (!work.IsValid() || zone == kSnapNone)
			return r;
		if (zone == kSnapCenter) {
			const float cw = floorf(work.Width() * 0.72f);
			const float ch = floorf(work.Height() * 0.78f);
			r.left = floorf(work.left + (work.Width() - cw) * 0.5f);
			r.top = floorf(work.top + (work.Height() - ch) * 0.5f);
			r.right = r.left + cw;
			r.bottom = r.top + ch;
			return r;
		}
		const float g = gap > 0.0f ? gap : 0.0f;
		const float hg = floorf(g * 0.5f);
		const float mx = floorf((work.left + work.right) * 0.5f);
		const float my = floorf((work.top + work.bottom) * 0.5f);
		const bool left = zone == kSnapLeft || zone == kSnapTopLeft || zone == kSnapBottomLeft;
		const bool right = zone == kSnapRight || zone == kSnapTopRight || zone == kSnapBottomRight;
		const bool top = zone == kSnapTopLeft || zone == kSnapTopRight;
		const bool bot = zone == kSnapBottomLeft || zone == kSnapBottomRight;
		r.left = right ? (mx + 1.0f + hg) : (work.left + g);
		r.right = left ? (mx - hg) : (work.right - g);
		r.top = bot ? (my + 1.0f + hg) : (work.top + g);
		r.bottom = top ? (my - hg) : (work.bottom - g);
		return r;
	}

	static void ClampSizeLimits(float& w, float& h, const SnapSizeLimits& lim)
	{
		if (lim.minWidth > 0.0f && w < lim.minWidth) w = lim.minWidth;
		if (lim.maxWidth > 0.0f && w > lim.maxWidth) w = lim.maxWidth;
		if (lim.minHeight > 0.0f && h < lim.minHeight) h = lim.minHeight;
		if (lim.maxHeight > 0.0f && h > lim.maxHeight) h = lim.maxHeight;
	}

	static SnapRect ComputeSnapContentRect(SnapZone zone,
		const SnapRect& work, const SnapDecorInsets& in,
		const SnapSizeLimits& lim, float gap = 0.0f)
	{
		SnapRect o = ComputeSnapOuterRect(zone, work, gap);
		SnapRect c = { o.left + in.left, o.top + in.top,
			o.right - in.right, o.bottom - in.bottom };
		float w = c.Width(), h = c.Height();
		ClampSizeLimits(w, h, lim);
		if (zone == kSnapRight || zone == kSnapTopRight || zone == kSnapBottomRight)
			c.left = c.right - w;
		else
			c.right = c.left + w;
		if (zone == kSnapBottomLeft || zone == kSnapBottomRight)
			c.top = c.bottom - h;
		else
			c.bottom = c.top + h;
		return c;
	}

	static SnapRect ComputeUnsnapContentRect(const SnapRect& cur,
		const SnapRect& pre, float px, const SnapRect& work, float ratio = 0.5f)
	{
		if (!pre.IsValid() || pre.Width() <= 0.0f || pre.Height() <= 0.0f)
			return cur;
		const float r = ratio < 0.0f ? 0.0f : (ratio > 1.0f ? 1.0f : ratio);
		const float tw = pre.Width(), th = pre.Height();
		float left = floorf(px - tw * r);
		if (work.IsValid()) {
			if (left < work.left) left = work.left;
			if (left + tw > work.right) left = work.right - tw;
		}
		SnapRect out = { left, cur.top, left + tw, cur.top + th };
		return out;
	}

	static SnapRect ClampOuterRectToWorkArea(const SnapRect& outer, const SnapRect& work)
	{
		if (!outer.IsValid() || !work.IsValid())
			return outer;
		float w = outer.Width() > work.Width() ? work.Width() : outer.Width();
		float h = outer.Height() > work.Height() ? work.Height() : outer.Height();
		float l = outer.left < work.left ? work.left
			: (outer.left + w > work.right ? work.right - w : outer.left);
		float t = outer.top < work.top ? work.top
			: (outer.top + h > work.bottom ? work.bottom - h : outer.top);
		SnapRect r = { l, t, l + w, t + h };
		return r;
	}

	static bool StepPullAwayDistance(float& d, float dx, float dy, float lim = 16.0f)
	{
		d += sqrtf(dx * dx + dy * dy);
		return d > lim;
	}
};

}	// namespace BPrivate
#endif	// _RENKU_SNAP_ZONE_SOLVER_H
