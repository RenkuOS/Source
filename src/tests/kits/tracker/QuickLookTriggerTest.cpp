/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


/*!	Unit tests for Tracker's Quick Look Space-bar & selection trigger logic.

	Build and run from the top of the source tree:
		g++ -std=c++98 -Wall -Wextra -Werror \
			-I src/kits/tracker \
			src/tests/kits/tracker/QuickLookTriggerTest.cpp \
			-o /tmp/QuickLookTriggerTest && /tmp/QuickLookTriggerTest
*/


#include <stdio.h>
#include <string.h>

#include "QuickLookTrigger.h"


static int sPassed = 0;
static int sFailed = 0;


static void
check(bool condition, const char* name)
{
	if (condition) {
		printf("PASS: %s\n", name);
		sPassed++;
	} else {
		fprintf(stderr, "FAIL: %s\n", name);
		sFailed++;
	}
}


static void
test_space_triggers_when_idle_and_selected()
{
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, false, false, 1,
			false) == BPrivate::kQuickLookKeyToggle,
		"plain Space with 1 selected item triggers Quick Look");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, false, false, 3,
			false) == BPrivate::kQuickLookKeyToggle,
		"plain Space with multiple selected items triggers Quick Look");
	// Lock keys (Caps/Num/Scroll) must not suppress Space Quick Look.
	check(BPrivate::ClassifyQuickLookKeyAction(' ',
			B_CAPS_LOCK | B_NUM_LOCK | B_SCROLL_LOCK, false, false, false, 1,
			false) == BPrivate::kQuickLookKeyToggle,
		"Space with lock modifiers only still triggers Quick Look");
}


static void
test_space_suppressed_by_guards()
{
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, false, false, 0,
			false) == BPrivate::kQuickLookKeyIgnore,
		"Space with empty selection does not trigger Quick Look");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, false, false, -1,
			false) == BPrivate::kQuickLookKeyIgnore,
		"Space with negative selection count does not trigger Quick Look");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, true, false, false, 1,
			false) == BPrivate::kQuickLookKeyIgnore,
		"Space while inline-renaming does not trigger Quick Look");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, true, false, 1,
			false) == BPrivate::kQuickLookKeyIgnore,
		"Space during type-ahead filtering does not trigger Quick Look");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, false, true, 1,
			false) == BPrivate::kQuickLookKeyIgnore,
		"Space during classic type-ahead burst does not trigger Quick Look");
	check(BPrivate::ClassifyQuickLookKeyAction(' ',
			BPrivate::kQuickLookBlockingModifiers, false, false, false, 1,
			false) == BPrivate::kQuickLookKeyIgnore,
		"Space with modifier keys does not trigger Quick Look");
	check(BPrivate::ClassifyQuickLookKeyAction('a', 0, false, false, false, 1,
			false) == BPrivate::kQuickLookKeyIgnore,
		"non-Space character does not trigger Quick Look");
	check(BPrivate::ClassifyQuickLookKeyAction('\n', 0, false, false, false, 1,
			false) == BPrivate::kQuickLookKeyIgnore,
		"Return key does not trigger Quick Look");
}


static void
test_key_repeat_suppression()
{
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, false, false, 1,
			false) == BPrivate::kQuickLookKeyToggle,
		"initial Space press classifies as Quick Look toggle");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, false, false, 1,
			true) == BPrivate::kQuickLookKeyConsumeRepeat,
		"repeated Space press classifies as consume-without-toggling");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, false, false, 0,
			true) == BPrivate::kQuickLookKeyIgnore,
		"repeated Space with empty selection is ignored");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, true, false, false, 1,
			true) == BPrivate::kQuickLookKeyIgnore,
		"repeated Space during rename is ignored");
	check(BPrivate::ClassifyQuickLookKeyAction(' ', 0, false, true, false, 1,
			true) == BPrivate::kQuickLookKeyIgnore,
		"repeated Space during type-ahead filtering is ignored");
	check(BPrivate::ClassifyQuickLookKeyAction(' ',
			BPrivate::kQuickLookBlockingModifiers, false, false, false, 1,
			true) == BPrivate::kQuickLookKeyIgnore,
		"repeated Space with modifier is ignored");

	check(!BPrivate::IsQuickLookKeyRepeat(0),
		"omitted key_repeat (0) is an initial press");
	check(!BPrivate::IsQuickLookKeyRepeat(1),
		"virtio initial key_repeat (1) is not treated as auto-repeat");
	check(BPrivate::IsQuickLookKeyRepeat(2),
		"key_repeat (2) is treated as auto-repeat");
	check(!BPrivate::IsQuickLookKeyRepeat(-1),
		"negative key_repeat is not treated as auto-repeat");
}


static void
test_selection_update_and_protocol_constants()
{
	check(BPrivate::ShouldNotifyQuickLookOnSelection(1),
		"single selection notifies running Quick Look");
	check(!BPrivate::ShouldNotifyQuickLookOnSelection(0),
		"empty selection does not notify Quick Look");
	check(!BPrivate::ShouldNotifyQuickLookOnSelection(2),
		"multi-selection does not spam Quick Look updates");
	check(!BPrivate::ShouldNotifyQuickLookOnSelection(-1),
		"negative selection count does not notify Quick Look");

	check(BPrivate::QuickLookMessageWhat(true) == BPrivate::kMsgQuickLookToggle,
		"toggle request uses 'qltg' message code");
	check(BPrivate::QuickLookMessageWhat(false) == BPrivate::kMsgQuickLookUpdate,
		"selection update uses 'qlup' message code");
	check(strcmp(BPrivate::kQuickLookSignature,
			"application/x-vnd.RenkuOS-QuickLook") == 0,
		"Quick Look signature matches RenkuQuickLook app_signature");
	check(strcmp(BPrivate::kQuickLookAppName, "QuickLook") == 0,
		"primary app name matches installed QuickLook binary name");
	check(strcmp(BPrivate::kQuickLookFallbackPath,
			"/boot/system/apps/QuickLook") == 0,
		"primary fallback executable path matches installed QuickLook path");
	check(strcmp(BPrivate::kQuickLookLegacyAppName, "RenkuQuickLook") == 0,
		"legacy app name matches previous RenkuQuickLook binary name");
	check(strcmp(BPrivate::kQuickLookLegacyFallbackPath,
			"/boot/system/apps/RenkuQuickLook") == 0,
		"legacy fallback executable path matches previous RenkuQuickLook path");
	check(BPrivate::kQuickLookSendTimeout > 0
			&& BPrivate::kQuickLookSendTimeout <= 250000,
		"Quick Look IPC send timeout is bounded to prevent Tracker stalls");
}


int
main()
{
	test_space_triggers_when_idle_and_selected();
	test_space_suppressed_by_guards();
	test_key_repeat_suppression();
	test_selection_update_and_protocol_constants();

	printf("\n%d passed, %d failed\n", sPassed, sFailed);
	return sFailed == 0 ? 0 : 1;
}
