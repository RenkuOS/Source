/*
 * Copyright 2026, RenkuOS Contributors. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef _QUICK_LOOK_TRIGGER_H
#define _QUICK_LOOK_TRIGGER_H


#ifdef __HAIKU__
#	include <InterfaceDefs.h>
#	include <SupportDefs.h>
#else
typedef unsigned int uint32;
typedef int int32;
typedef long long bigtime_t;

enum {
	B_SPACE			= 0x20,
	B_SHIFT_KEY		= 0x00000001,
	B_COMMAND_KEY	= 0x00000002,
	B_CONTROL_KEY	= 0x00000004,
	B_CAPS_LOCK		= 0x00000008,
	B_SCROLL_LOCK	= 0x00000010,
	B_NUM_LOCK		= 0x00000020,
	B_OPTION_KEY	= 0x00000040,
	B_MENU_KEY		= 0x00000080
};
#endif


namespace BPrivate {

static const char* const kQuickLookSignature
	= "application/x-vnd.RenkuOS-QuickLook";
static const char* const kQuickLookAppName
	= "QuickLook";
static const char* const kQuickLookFallbackPath
	= "/boot/system/apps/QuickLook";
static const char* const kQuickLookLegacyAppName
	= "RenkuQuickLook";
static const char* const kQuickLookLegacyFallbackPath
	= "/boot/system/apps/RenkuQuickLook";

static const uint32 kMsgQuickLookToggle
	= ((((uint32)'q') << 24) | (((uint32)'l') << 16)
		| (((uint32)'t') << 8) | ((uint32)'g'));
static const uint32 kMsgQuickLookUpdate
	= ((((uint32)'q') << 24) | (((uint32)'l') << 16)
		| (((uint32)'u') << 8) | ((uint32)'p'));

static const bigtime_t kQuickLookSendTimeout = 50000;

static const uint32 kQuickLookBlockingModifiers
	= B_SHIFT_KEY | B_COMMAND_KEY | B_CONTROL_KEY | B_OPTION_KEY | B_MENU_KEY;


enum QuickLookKeyAction {
	kQuickLookKeyIgnore = 0,
	kQuickLookKeyToggle,
	kQuickLookKeyConsumeRepeat
};


inline bool
IsQuickLookKeyRepeat(int32 keyRepeatCount)
{
	// KeyboardInputDevice omits "be:key_repeat" (default 0) on the initial press
	// and emits >= 2 on repeats; VirtioInputDevice emits 1 on the initial
	// press and >= 2 on repeats.
	return keyRepeatCount > 1;
}


inline QuickLookKeyAction
ClassifyQuickLookKeyAction(char key, uint32 modifiers, bool isEditingPose,
	bool isTypeAheadFiltering, bool isClassicTypeAheadActive,
	int32 selectedCount, bool isKeyRepeat)
{
	if (key != B_SPACE)
		return kQuickLookKeyIgnore;

	if ((modifiers & kQuickLookBlockingModifiers) != 0)
		return kQuickLookKeyIgnore;

	if (isEditingPose || isTypeAheadFiltering || isClassicTypeAheadActive)
		return kQuickLookKeyIgnore;

	if (selectedCount <= 0)
		return kQuickLookKeyIgnore;

	return isKeyRepeat ? kQuickLookKeyConsumeRepeat : kQuickLookKeyToggle;
}


inline bool
ShouldNotifyQuickLookOnSelection(int32 selectedCount)
{
	return selectedCount == 1;
}


inline uint32
QuickLookMessageWhat(bool toggleOrLaunch)
{
	return toggleOrLaunch ? kMsgQuickLookToggle : kMsgQuickLookUpdate;
}

} // namespace BPrivate


#endif // _QUICK_LOOK_TRIGGER_H
