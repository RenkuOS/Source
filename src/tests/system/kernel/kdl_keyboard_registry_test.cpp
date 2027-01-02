/*
 * Copyright 2027, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../../../add-ons/kernel/drivers/input/hid_shared/kdl_keyboard_registry.h"


static void
test_registry_bss_zero_init_and_macbook_bt_proxy_disconnect()
{
	// Simulate kernel add-on .bss zero-initialization (no constructor invoked).
	KdlKeyboardRegistry registry;
	memset(&registry, 0, sizeof(registry));

	kdl_keyboard_config active;
	assert(!registry.Active(active));

	int proxyOwner = 1;
	int internalOwner = 2;

	// 1. Apple Bluetooth HID-proxy keyboard (05ac:820a) attaches first.
	kdl_keyboard_config btProxy = {
		&proxyOwner, 101, 9, 1, true, 1, 3, 6, true
	};
	registry.Register(btProxy);

	assert(registry.Active(active));
	assert(active.pipe == 101);

	// 2. Apple Internal Keyboard (05ac:0263) attaches second.
	kdl_keyboard_config internalKbd = {
		&internalOwner, 202, 10, 1, true, 1, 3, 6, true
	};
	registry.Register(internalKbd);

	// First full keyboard remains active while present.
	assert(registry.Active(active));
	assert(active.pipe == 101);

	// 3. Bluetooth switches out of HID-proxy mode -> 05ac:820a disconnects.
	registry.Unregister(&proxyOwner);

	// Internal Apple keyboard must automatically become the active KDL keyboard.
	assert(registry.Active(active));
	assert(active.pipe == 202);
	assert(active.reportSize == 10);
	assert(active.hasReportID);
	assert(active.reportID == 1);
	assert(active.modifierOffset == 1);
	assert(active.keyOffset == 3);
	assert(active.keyCount == 6);

	// 4. Unregistering the last keyboard leaves no stale pipe.
	registry.Unregister(&internalOwner);
	assert(!registry.Active(active));
}


static void
test_registry_prefers_output_report_and_promote()
{
	KdlKeyboardRegistry registry;
	registry.Reset();
	kdl_keyboard_config active;

	int keypadOwner = 1;
	int fullOwner1 = 2;
	int fullOwner2 = 3;

	kdl_keyboard_config keypad = {
		&keypadOwner, 10, 8, 0, false, 0, 2, 6, false
	};
	kdl_keyboard_config full1 = {
		&fullOwner1, 20, 8, 0, false, 0, 2, 6, true
	};
	kdl_keyboard_config full2 = {
		&fullOwner2, 30, 8, 0, false, 0, 2, 6, true
	};

	registry.Register(keypad);
	assert(registry.Active(active) && active.pipe == 10);

	// Full keyboard with LEDs supersedes LED-less keypad.
	registry.Register(full1);
	assert(registry.Active(active) && active.pipe == 20);

	registry.Register(full2);
	assert(registry.Active(active) && active.pipe == 20);

	// Emergency key pressed on full2 promotes it to active.
	registry.Promote(&fullOwner2);
	assert(registry.Active(active) && active.pipe == 30);

	// Unplugging full2 falls back to full1, then keypad.
	registry.Unregister(&fullOwner2);
	assert(registry.Active(active) && active.pipe == 20);
	registry.Unregister(&fullOwner1);
	assert(registry.Active(active) && active.pipe == 10);
}


static void
test_registry_capacity_and_eviction()
{
	KdlKeyboardRegistry registry;
	registry.Reset();
	int owners[20];
	for (int i = 0; i < 20; i++) {
		owners[i] = i;
		kdl_keyboard_config cfg = {
			&owners[i], (uint32)(100 + i), 8, 0, false, 0, 2, 6, false
		};
		registry.Register(cfg);
	}

	kdl_keyboard_config active;
	assert(registry.Active(active));
	assert(active.pipe == 100);

	// Even when full of LED-less entries, a full keyboard evicts one and
	// becomes active.
	int fullOwner = 99;
	kdl_keyboard_config full = {
		&fullOwner, 999, 8, 0, false, 0, 2, 6, true
	};
	registry.Register(full);
	assert(registry.Active(active));
	assert(active.pipe == 999);
}


int
main()
{
	test_registry_bss_zero_init_and_macbook_bt_proxy_disconnect();
	test_registry_prefers_output_report_and_promote();
	test_registry_capacity_and_eviction();
	printf("kdl_keyboard_registry_test: ALL PASSED\n");
	return 0;
}
