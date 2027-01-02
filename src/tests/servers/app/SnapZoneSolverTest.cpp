/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 * Host unit tests for BPrivate::SnapZoneSolver (C++98 + ASan/UBSan).
 */
#include <SnapZoneSolver.h>
#include <math.h>
#include <stdio.h>

using namespace BPrivate;

static int sFailures = 0;

static void CheckRect(const char* lbl, const SnapRect& r, float l, float t, float rr, float b)
{
	const float got[4] = { r.left, r.top, r.right, r.bottom };
	const float exp[4] = { l, t, rr, b };
	for (int i = 0; i < 4; i++) {
		if (fabsf(got[i] - exp[i]) > 0.51f) {
			fprintf(stderr, "FAIL [%s:%d]: want %.2f got %.2f\n", lbl, i, exp[i], got[i]);
			sFailures++;
		}
	}
}

int main()
{
	const SnapRect scr = { 0, 0, 1919, 1079 };
	const struct { SnapRect bar, want; } w[] = {
		{ { 0, 1048, 1919, 1079 }, { 0, 0, 1919, 1047 } },
		{ { 0, 0, 1919, 29 }, { 0, 30, 1919, 1079 } },
		{ { 1760, 0, 1919, 400 }, { 0, 0, 1759, 1079 } },
		{ { 0, 0, 149, 400 }, { 150, 0, 1919, 1079 } }
	};
	for (size_t i = 0; i < 4; i++)
		CheckRect("work", SnapZoneSolver::ComputeUsableWorkArea(scr, true, w[i].bar),
			w[i].want.left, w[i].want.top, w[i].want.right, w[i].want.bottom);

	const SnapRect scr2 = { 0, 0, 2047, 1279 };
	const struct { float x, y; SnapZone want; } z[] = {
		{ 1024, 600, BPrivate::kSnapNone }, { 4, 600, BPrivate::kSnapLeft },
		{ 2044, 600, BPrivate::kSnapRight }, { 1024, 5, BPrivate::kSnapMaximize },
		{ 4, 20, BPrivate::kSnapTopLeft }, { 2044, 30, BPrivate::kSnapTopRight },
		{ 6, 1250, BPrivate::kSnapBottomLeft }, { 2040, 1250, BPrivate::kSnapBottomRight }
	};
	for (size_t k = 0; k < 8; k++) {
		SnapZone got = SnapZoneSolver::DetectDragZone(z[k].x, z[k].y, scr2);
		if (got != z[k].want) { fprintf(stderr, "FAIL [z%lu]\n", (unsigned long)k); sFailures++; }
	}

	const SnapRect work = { 0, 0, 1999, 999 };
	const SnapDecorInsets dec = { 5, 26, 5, 5 };
	const SnapSizeLimits lim = { 200, 10000, 150, 10000 }, tight = { 200, 500, 150, 300 };
	CheckRect("left", SnapZoneSolver::ComputeSnapContentRect(BPrivate::kSnapLeft, work, dec, lim), 5, 26, 994, 994);
	CheckRect("right", SnapZoneSolver::ComputeSnapContentRect(BPrivate::kSnapRight, work, dec, lim), 1005, 26, 1994, 994);
	SnapRect qbr = SnapZoneSolver::ComputeSnapContentRect(BPrivate::kSnapBottomRight, work, dec, tight);
	if (fabsf(qbr.Width() - 500) > 0.5f || fabsf(qbr.Height() - 300) > 0.5f) sFailures++;
	SnapRect off = { 3000, 2000, 3800, 2600 };
	CheckRect("clamp", SnapZoneSolver::ClampOuterRectToWorkArea(off, work), 1199, 399, 1999, 999);

	const SnapRect sn = { 5, 26, 994, 994 }, pre = { 100, 100, 699, 499 };
	SnapRect res = SnapZoneSolver::ComputeUnsnapContentRect(sn, pre, 400, work);
	if (fabsf(res.Width() - 599) > 0.5f || fabs(res.Height() - 399) > 0.5f || res.left > 400 || res.right < 400) sFailures++;
	SnapRect resGrab = SnapZoneSolver::ComputeUnsnapContentRect(sn, pre, 200, work, 0.1f);
	if (fabsf(resGrab.left - 140.0f) > 0.5f) sFailures++;
	const SnapRect dst = { 0, 0, 1023, 767 };
	CheckRect("proj", SnapZoneSolver::ProjectBarToScreen(scr, w[0].bar, dst), 0, 736, 1023, 767);
	float dist = 0.0f;
	if (SnapZoneSolver::StepPullAwayDistance(dist, 5, 0)
		|| SnapZoneSolver::StepPullAwayDistance(dist, 10, 0)
		|| !SnapZoneSolver::StepPullAwayDistance(dist, 2, 0)) sFailures++;

	if (sFailures > 0) { fprintf(stderr, "SnapZoneSolverTest: %d FAILURES\n", sFailures); return 1; }
	printf("SnapZoneSolverTest: ALL PASSED\n");
	return 0;
}
