/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Host unit tests for BPrivate::SnapZoneSolver (C++98 + ASan/UBSan).
 */

#include <SnapZoneSolver.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

using BPrivate::SnapDecorInsets;
using BPrivate::SnapRect;
using BPrivate::SnapSizeLimits;
using BPrivate::SnapZone;
using BPrivate::SnapZoneSolver;

static int sFailures = 0;

static void
CheckNear(const char* label, float actual, float expected)
{
	if (fabsf(actual - expected) > 0.51f) {
		fprintf(stderr, "FAIL [%s]: expected %.2f, got %.2f\n",
			label, expected, actual);
		sFailures++;
	}
}

static void
CheckZone(const char* label, SnapZone actual, SnapZone expected)
{
	if (actual != expected) {
		fprintf(stderr, "FAIL [%s]: expected zone %d, got %d\n",
			label, (int)expected, (int)actual);
		sFailures++;
	}
}

static void
TestUsableWorkAreaExcludesDeskbar()
{
	SnapRect screen = { 0.0f, 0.0f, 1919.0f, 1079.0f };

	// Bottom full-width Deskbar (height 32)
	SnapRect bottomBar = { 0.0f, 1048.0f, 1919.0f, 1079.0f };
	SnapRect work = SnapZoneSolver::ComputeUsableWorkArea(screen, true, bottomBar);
	CheckNear("bottom.left", work.left, 0.0f);
	CheckNear("bottom.top", work.top, 0.0f);
	CheckNear("bottom.right", work.right, 1919.0f);
	CheckNear("bottom.bottom", work.bottom, 1047.0f);

	// Top full-width Deskbar
	SnapRect topBar = { 0.0f, 0.0f, 1919.0f, 29.0f };
	work = SnapZoneSolver::ComputeUsableWorkArea(screen, true, topBar);
	CheckNear("top.top", work.top, 30.0f);
	CheckNear("top.bottom", work.bottom, 1079.0f);

	// Right vertical Deskbar
	SnapRect rightBar = { 1760.0f, 0.0f, 1919.0f, 400.0f };
	work = SnapZoneSolver::ComputeUsableWorkArea(screen, true, rightBar);
	CheckNear("right.left", work.left, 0.0f);
	CheckNear("right.right", work.right, 1759.0f);

	// Left vertical Deskbar
	SnapRect leftBar = { 0.0f, 0.0f, 149.0f, 400.0f };
	work = SnapZoneSolver::ComputeUsableWorkArea(screen, true, leftBar);
	CheckNear("left.left", work.left, 150.0f);
	CheckNear("left.right", work.right, 1919.0f);
}

static void
TestDetectDragZonesEdgesAndCorners()
{
	SnapRect screen = { 0.0f, 0.0f, 2047.0f, 1279.0f };

	CheckZone("center",
		SnapZoneSolver::DetectDragZone(1024.0f, 600.0f, screen),
		BPrivate::kSnapNone);
	CheckZone("left-mid",
		SnapZoneSolver::DetectDragZone(4.0f, 600.0f, screen),
		BPrivate::kSnapLeft);
	CheckZone("right-mid",
		SnapZoneSolver::DetectDragZone(2044.0f, 600.0f, screen),
		BPrivate::kSnapRight);
	CheckZone("top-mid",
		SnapZoneSolver::DetectDragZone(1024.0f, 5.0f, screen),
		BPrivate::kSnapMaximize);
	CheckZone("top-left",
		SnapZoneSolver::DetectDragZone(4.0f, 20.0f, screen),
		BPrivate::kSnapTopLeft);
	CheckZone("top-right",
		SnapZoneSolver::DetectDragZone(2044.0f, 30.0f, screen),
		BPrivate::kSnapTopRight);
	CheckZone("bottom-left",
		SnapZoneSolver::DetectDragZone(6.0f, 1250.0f, screen),
		BPrivate::kSnapBottomLeft);
	CheckZone("bottom-right",
		SnapZoneSolver::DetectDragZone(2040.0f, 1250.0f, screen),
		BPrivate::kSnapBottomRight);
}

static void
TestComputeSnapContentRectRespectsDecorAndLimits()
{
	SnapRect work = { 0.0f, 0.0f, 1999.0f, 999.0f };
	SnapDecorInsets decor = { 5.0f, 26.0f, 5.0f, 5.0f };
	SnapSizeLimits limits = { 200.0f, 10000.0f, 150.0f, 10000.0f };

	// Left half: outer [0..999, 0..999] -> content [5..994, 26..994]
	SnapRect left = SnapZoneSolver::ComputeSnapContentRect(
		BPrivate::kSnapLeft, work, decor, limits, 0.0f);
	CheckNear("left.l", left.left, 5.0f);
	CheckNear("left.t", left.top, 26.0f);
	CheckNear("left.r", left.right, 994.0f);
	CheckNear("left.b", left.bottom, 994.0f);

	// Right half: outer [1000..1999, 0..999] -> content [1005..1994, 26..994]
	SnapRect right = SnapZoneSolver::ComputeSnapContentRect(
		BPrivate::kSnapRight, work, decor, limits, 0.0f);
	CheckNear("right.l", right.left, 1005.0f);
	CheckNear("right.r", right.right, 1994.0f);

	// Bottom-right quarter with restrictive maxWidth/maxHeight
	SnapSizeLimits tight = { 200.0f, 500.0f, 150.0f, 300.0f };
	SnapRect qbr = SnapZoneSolver::ComputeSnapContentRect(
		BPrivate::kSnapBottomRight, work, decor, tight, 0.0f);
	CheckNear("qbr.w", qbr.Width(), 500.0f);
	CheckNear("qbr.h", qbr.Height(), 300.0f);
}

static void
TestUnsnapRestoresSizeUnderPointer()
{
	SnapRect work = { 0.0f, 0.0f, 1999.0f, 999.0f };
	SnapRect snapped = { 5.0f, 26.0f, 994.0f, 994.0f };
	SnapRect preSnap = { 100.0f, 100.0f, 699.0f, 499.0f }; // 599 x 399

	SnapRect restored = SnapZoneSolver::ComputeUnsnapContentRect(
		snapped, preSnap, 400.0f, work);
	CheckNear("unsnap.w", restored.Width(), 599.0f);
	CheckNear("unsnap.h", restored.Height(), 399.0f);
	// Should remain anchored near pointerX = 400
	if (restored.left > 400.0f || restored.right < 400.0f) {
		fprintf(stderr, "FAIL [unsnap.x]: pointer 400 outside [%.1f..%.1f]\n",
			restored.left, restored.right);
		sFailures++;
	}
}

int
main()
{
	TestUsableWorkAreaExcludesDeskbar();
	TestDetectDragZonesEdgesAndCorners();
	TestComputeSnapContentRectRespectsDecorAndLimits();
	TestUnsnapRestoresSizeUnderPointer();

	if (sFailures > 0) {
		fprintf(stderr, "SnapZoneSolverTest: %d FAILURES\n", sFailures);
		return 1;
	}
	printf("SnapZoneSolverTest: ALL PASSED\n");
	return 0;
}
