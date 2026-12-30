/*
 * Copyright 2026 RenkuOS Contributors
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <stdint.h>
#include <stdio.h>

#include "BarDrawState.h"


static int sFailures = 0;


#define CHECK_TRUE(cond) \
	do { \
		if (!(cond)) { \
			fprintf(stderr, "FAIL %s:%d: expected true: %s\n", \
				__FILE__, __LINE__, #cond); \
			sFailures++; \
		} \
	} while (0)


static void
TestInitialStateAlwaysDraws()
{
	BarDrawState state;
	bar_draw_state_reset(&state);
	uint32_t c0 = bar_color_pack(0, 128, 0, 255);
	uint32_t c1 = bar_color_pack(255, 255, 255, 255);
	CHECK_TRUE(bar_draw_state_changed(&state, 0.0f, c0, c1));
}


static void
TestUnchangedIdleBarSkipsDraw()
{
	BarDrawState state;
	bar_draw_state_reset(&state);

	uint32_t barColor = bar_color_pack(0, 180, 0, 255);
	uint32_t fracColor = bar_color_pack(240, 240, 240, 255);

	bar_draw_state_update(&state, 0.0f, barColor, fracColor);
	CHECK_TRUE(!bar_draw_state_changed(&state, 0.0f, barColor, fracColor));
}


static void
TestHeightOrColorChangeTriggersDraw()
{
	BarDrawState state;
	bar_draw_state_reset(&state);

	uint32_t barColor = bar_color_pack(0, 180, 0, 255);
	uint32_t fracColor = bar_color_pack(240, 240, 240, 255);
	bar_draw_state_update(&state, 3.0f, barColor, fracColor);

	// 1px height change
	CHECK_TRUE(bar_draw_state_changed(&state, 4.0f, barColor, fracColor));
	// 1-shade fraction color change (e.g. small CPU load change)
	CHECK_TRUE(bar_draw_state_changed(&state, 3.0f, barColor,
		bar_color_pack(239, 240, 240, 255)));
	// Bar color change (e.g. memory shifting toward swap or theme change)
	CHECK_TRUE(bar_draw_state_changed(&state, 3.0f,
		bar_color_pack(10, 180, 0, 255), fracColor));

	// Reset forces next draw
	bar_draw_state_reset(&state);
	CHECK_TRUE(bar_draw_state_changed(&state, 3.0f, barColor, fracColor));
}


int
main()
{
	TestInitialStateAlwaysDraws();
	TestUnchangedIdleBarSkipsDraw();
	TestHeightOrColorChangeTriggersDraw();

	if (sFailures != 0) {
		fprintf(stderr, "BarDrawStateTest: %d failure(s)\n", sFailures);
		return 1;
	}

	printf("BarDrawStateTest: all tests passed\n");
	return 0;
}
