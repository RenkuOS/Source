/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "WindowLamp.h"

#include <math.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


// The window, and points it pours into: below it (a taskbar), to either
// side, onto its own tab, and its middle
static const BRect kFrame(100, 100, 500, 400);
static const BPoint kPoints[] = {
	BPoint(300, 780), BPoint(1200, 250), BPoint(-50, 260), BPoint(480, 108),
	BPoint(300, 250)
};
static const int32 kPointCount = sizeof(kPoints) / sizeof(kPoints[0]);


static bool
near(BPoint a, BPoint b, float tolerance)
{
	return fabsf(a.x - b.x) <= tolerance && fabsf(a.y - b.y) <= tolerance;
}


class WindowLampTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(WindowLampTest);
	CPPUNIT_TEST(StartsAsTheWindow);
	CPPUNIT_TEST(EndsInThePoint);
	CPPUNIT_TEST(StaysBetweenWindowAndPoint);
	CPPUNIT_TEST(RestoreRunsBackwards);
	CPPUNIT_TEST_SUITE_END();

public:
	void StartsAsTheWindow()
	{
		for (int32 i = 0; i < kPointCount; i++) {
			WindowLamp lamp;
			lamp.SetTo(kFrame, kPoints[i], true, 0);
			CPPUNIT_ASSERT(near(lamp.PointAt(0, 0), kFrame.LeftTop(), 0.01f));
			CPPUNIT_ASSERT(near(lamp.PointAt(1, 0), kFrame.RightTop(), 0.01f));
			CPPUNIT_ASSERT(near(lamp.PointAt(0, 1), kFrame.LeftBottom(),
				0.01f));
			CPPUNIT_ASSERT(near(lamp.PointAt(1, 1), kFrame.RightBottom(),
				0.01f));
		}
	}

	void EndsInThePoint()
	{
		for (int32 i = 0; i < kPointCount; i++) {
			WindowLamp lamp;
			lamp.SetTo(kFrame, kPoints[i], true, 0);
			CPPUNIT_ASSERT(!lamp.Step(WindowLamp::kDuration));
			for (float u = 0; u <= 1; u += 0.25f) {
				for (float v = 0; v <= 1; v += 0.25f)
					CPPUNIT_ASSERT(near(lamp.PointAt(u, v), kPoints[i], 2.01f));
			}
		}
	}

	void StaysBetweenWindowAndPoint()
	{
		for (int32 i = 0; i < kPointCount; i++) {
			const BPoint point = kPoints[i];
			const BRect box(min_c(kFrame.left, point.x) - 3,
				min_c(kFrame.top, point.y) - 3,
				max_c(kFrame.right, point.x) + 3,
				max_c(kFrame.bottom, point.y) + 3);

			WindowLamp lamp;
			lamp.SetTo(kFrame, point, true, 0);
			for (bigtime_t time = 0; time <= WindowLamp::kDuration;
					time += 15000) {
				lamp.Step(time);
				for (float u = 0; u <= 1; u += 0.1f) {
					for (float v = 0; v <= 1; v += 0.1f)
						CPPUNIT_ASSERT(box.Contains(lamp.PointAt(u, v)));
				}
			}
		}
	}

	void RestoreRunsBackwards()
	{
		for (int32 i = 0; i < kPointCount; i++) {
			WindowLamp lamp;
			lamp.SetTo(kFrame, kPoints[i], false, 1000);
			CPPUNIT_ASSERT(near(lamp.PointAt(0.5f, 0.5f), kPoints[i], 2.01f));
			CPPUNIT_ASSERT(!lamp.Step(1000 + WindowLamp::kDuration));
			CPPUNIT_ASSERT(near(lamp.PointAt(0, 0), kFrame.LeftTop(), 0.01f));
			CPPUNIT_ASSERT(near(lamp.PointAt(1, 1), kFrame.RightBottom(),
				0.01f));
		}
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(WindowLampTest, getTestSuiteName());
