/*
 * Copyright 2009-2011, Haiku, Inc. All rights reserved.
 * Copyright 2027, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Lotz <mmlr@mlotz.ch>
 */

#include <debug.h>
#include <debugger_keymaps.h>
#include <string.h>

#include "usb_keyboard_report.h"

static bool sUseUSBKeyboard = false;
static uint8 sUSBTransferData[64];
static uint8 sLastTransferData[64];
static usb_keyboard_layout sLayout;
static void *sUSBPipe = NULL;

// simple ring buffer
static int sBufferedChars[32];
static uint8 sBufferSize = sizeof(sBufferedChars) / sizeof(sBufferedChars[0]);
static uint8 sBufferedCharCount = 0;
static uint8 sBufferWriteIndex = 0;
static uint8 sBufferReadIndex = 0;


static void
enter_debugger(void)
{
	sUseUSBKeyboard = false;
	sBufferedCharCount = 0;
	sBufferWriteIndex = 0;
	sBufferReadIndex = 0;
	memset(sUSBTransferData, 0, sizeof(sUSBTransferData));
	memset(sLastTransferData, 0, sizeof(sLastTransferData));

	if (!has_debugger_command("get_usb_keyboard_config")
		|| !has_debugger_command("get_usb_pipe_for_id")
		|| !has_debugger_command("usb_process_transfer")) {
		return;
	}

	unset_debug_variable("_usbPipe");
	unset_debug_variable("_usbPipeID");
	unset_debug_variable("_usbReportSize");
	unset_debug_variable("_usbReportID");
	unset_debug_variable("_usbHasReportID");
	unset_debug_variable("_usbModifierOffset");
	unset_debug_variable("_usbKeyOffset");
	unset_debug_variable("_usbKeyCount");

	evaluate_debug_command("get_usb_keyboard_config");
	uint64 reportSizeVal = get_debug_variable("_usbReportSize", 0);
	if (reportSizeVal == 0 || reportSizeVal > sizeof(sUSBTransferData))
		return;

	size_t reportSize = (size_t)reportSizeVal;
	uint64 reportIDVal = get_debug_variable("_usbReportID", 0);
	if (reportIDVal > 0xff)
		return;

	usb_keyboard_layout layout;
	layout.reportSize = reportSize;
	layout.hasReportID = get_debug_variable("_usbHasReportID", 0) != 0;
	layout.reportID = (uint8)reportIDVal;
	uint64 defaultModOffset = layout.hasReportID ? 1 : 0;
	uint64 defaultKeyOffset = layout.hasReportID ? 3 : 2;
	uint64 defaultKeyCount = reportSize > defaultKeyOffset
		? reportSize - defaultKeyOffset : 0;
	uint64 modOffset = get_debug_variable("_usbModifierOffset",
		defaultModOffset);
	uint64 keyOffset = get_debug_variable("_usbKeyOffset", defaultKeyOffset);
	uint64 keyCount = get_debug_variable("_usbKeyCount", defaultKeyCount);
	if (modOffset > 0xff || keyOffset > 0xff || keyCount > 0xff)
		return;

	layout.modifierOffset = (uint8)modOffset;
	layout.keyOffset = (uint8)keyOffset;
	layout.keyCount = (uint8)keyCount;
	if (!usb_keyboard_layout_valid(layout, sizeof(sUSBTransferData)))
		return;

	evaluate_debug_command("get_usb_pipe_for_id");
	sUSBPipe = (void *)(addr_t)get_debug_variable("_usbPipe", 0);
	if (sUSBPipe == NULL)
		return;

	sLayout = layout;
	sUseUSBKeyboard = true;
}


static void
exit_debugger(void)
{
	if (sUseUSBKeyboard) {
		// make sure a possibly pending transfer is canceled
		set_debug_variable("_usbPipe", (uint64)(addr_t)sUSBPipe);
		evaluate_debug_command("usb_process_transfer cancel");
		sUseUSBKeyboard = false;
	}
}


static void
write_key(int key)
{
	if (sBufferedCharCount >= sBufferSize)
		return;

	sBufferedChars[sBufferWriteIndex++] = key;
	sBufferWriteIndex %= sBufferSize;
	sBufferedCharCount++;
}


static int
debugger_getchar(void)
{
	if (!sUseUSBKeyboard)
		return -1;

	if (sBufferedCharCount == 0) {
		set_debug_variable("_usbPipe", (uint64)(addr_t)sUSBPipe);
		set_debug_variable("_usbTransferData",
			(uint64)(addr_t)sUSBTransferData);
		set_debug_variable("_usbTransferLength", (uint64)sLayout.reportSize);
		unset_debug_variable("_usbTransferActualLength");

		status_t status = evaluate_debug_command("usb_process_transfer");
		if (status == B_DEV_PENDING)
			return -1;

		if (status != B_OK) {
			// try clearing a possibly set halt due to toggle mismatches
			evaluate_debug_command("usb_clear_stall");
			return -1;
		}

		uint64 actualLengthVal = get_debug_variable("_usbTransferActualLength",
			(uint64)sLayout.reportSize);
		size_t actualLength = actualLengthVal > sLayout.reportSize
			? sLayout.reportSize : (size_t)actualLengthVal;

		int decoded[32];
		size_t count = usb_keyboard_decode_report(sLayout, sUSBTransferData,
			actualLength, sLastTransferData, decoded,
			sizeof(decoded) / sizeof(decoded[0]), kUnshiftedKeymap,
			kShiftedKeymap, kAltedKeymap);
		memset(sUSBTransferData, 0, sLayout.reportSize);
		for (size_t i = 0; i < count; i++)
			write_key(decoded[i]);
	}

	if (sBufferedCharCount == 0)
		return -1;

	int result = sBufferedChars[sBufferReadIndex++];
	sBufferReadIndex %= sBufferSize;
	sBufferedCharCount--;
	return result;
}


static status_t
std_ops(int32 op, ...)
{
	if (op == B_MODULE_INIT || op == B_MODULE_UNINIT)
		return B_OK;

	return B_BAD_VALUE;
}


static struct debugger_module_info sModuleInfo = {
	{
		"debugger/usb_keyboard/v1",
		0,
		&std_ops
	},

	&enter_debugger,
	&exit_debugger,
	NULL,
	&debugger_getchar
};

module_info *modules[] = {
	(module_info *)&sModuleInfo,
	NULL
};
