/*
 * Copyright 2026, RenkuOS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * Host unit tests for BPrivate::WorkspaceSlideSolver (C++98 + ASan/UBSan).
 */

#include <WorkspaceSlideSolver.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

using BPrivate::WorkspaceSlideDirection;
using BPrivate::WorkspaceSlideFrame;
using BPrivate::WorkspaceSlideSolver;
using BPrivate::WorkspaceSpan;

static int sFailures = 0;

static void
CheckBool(const char* label, bool actual, bool expected)
{
	if (actual != expected) {
		fprintf(stderr, "FAIL [%s]: expected %d, got %d\n",
			label, (int)expected, (int)actual);
		sFailures++;
	}
}

static void
CheckInt(const char* label, int actual, int expected)
{
	if (actual != expected) {
		fprintf(stderr, "FAIL [%s]: expected %d, got %d\n",
			label, expected, actual);
		sFailures++;
	}
}

static void
CheckTrue(const char* label, bool cond)
{
	if (!cond) {
		fprintf(stderr, "FAIL [%s]\n", label);
		sFailures++;
	}
}

static void
TestSlideDirectionAndEasing()
{
	WorkspaceSlideDirection d = WorkspaceSlideSolver::ComputeSlideDirection(4, 1, 0, 1);
	CheckInt("0->1 dx", d.dirX, 1);
	CheckInt("0->1 dy", d.dirY, 0);

	d = WorkspaceSlideSolver::ComputeSlideDirection(2, 2, 1, 2);
	CheckInt("2x2 1->2 dx", d.dirX, 1);
	CheckInt("2x2 1->2 dy", d.dirY, 0);

	d = WorkspaceSlideSolver::ComputeSlideDirection(2, 2, 0, 2);
	CheckInt("2x2 0->2 dx", d.dirX, 0);
	CheckInt("2x2 0->2 dy", d.dirY, 1);

	WorkspaceSlideFrame f0 = WorkspaceSlideSolver::EvaluateSlide(0, 2048, 1280, 1, 0);
	CheckBool("slide t=0 finished", f0.finished, false);
	CheckInt("slide t=0 fromX", f0.fromOffsetX, 0);
	CheckInt("slide t=0 toX", f0.toOffsetX, 2048 + WorkspaceSlideSolver::kGutterPixels);

	WorkspaceSlideFrame fMid = WorkspaceSlideSolver::EvaluateSlide(
		WorkspaceSlideSolver::kSlideDurationUs / 4, 2048, 1280, 1, 0);
	CheckBool("slide mid finished", fMid.finished, false);
	CheckTrue("slide mid moving left", fMid.fromOffsetX < -600 && fMid.fromOffsetX > -2000);
	int gutter = fMid.toOffsetX - (fMid.fromOffsetX + 2048);
	CheckInt("slide constant gutter", gutter, WorkspaceSlideSolver::kGutterPixels);

	WorkspaceSlideFrame fEnd = WorkspaceSlideSolver::EvaluateSlide(
		WorkspaceSlideSolver::kSlideDurationUs, 2048, 1280, 1, 0);
	CheckBool("slide end finished", fEnd.finished, true);
	CheckInt("slide end toX", fEnd.toOffsetX, 0);
	CheckInt("slide end toY", fEnd.toOffsetY, 0);
}

static void
TestSpanClampingHandlesMixedResolutions()
{
	// Outgoing 2048 shifted by -1100 on a 2880-wide target
	WorkspaceSpan s = WorkspaceSlideSolver::ClipSpan(2880, 2048, -1100);
	CheckInt("from dstStart", s.dstStart, 0);
	CheckInt("from srcStart", s.srcStart, 1100);
	CheckInt("from count", s.count, 948);

	// Incoming 2880 shifted by +972 on a 2880-wide target
	WorkspaceSpan t = WorkspaceSlideSolver::ClipSpan(2880, 2880, 972);
	CheckInt("to dstStart", t.dstStart, 972);
	CheckInt("to srcStart", t.srcStart, 0);
	CheckInt("to count", t.count, 1908);

	// Completely off-screen
	WorkspaceSpan off = WorkspaceSlideSolver::ClipSpan(1920, 1920, 1950);
	CheckInt("off count", off.count, 0);
}

int
main()
{
	TestSlideDirectionAndEasing();
	TestSpanClampingHandlesMixedResolutions();

	if (sFailures > 0) {
		fprintf(stderr, "WorkspaceSlideSolverTest: %d failure(s)\n", sFailures);
		return 1;
	}
	printf("WorkspaceSlideSolverTest: all tests passed.\n");
	return 0;
}
