/*
 * Copyright 2008-2011 Michael Lotz <mmlr@mlotz.ch>
 * Distributed under the terms of the MIT license.
 */


#include <new>
#include <stdlib.h>
#include <string.h>

#include <interface/InterfaceDefs.h>
#include <usb/USB_hid.h>
#include <usb/USB_hid_page_consumer.h>
#include <util/AutoLock.h>

#include <debug.h>
#include <driver_settings.h>
#include <kernel.h>

#include "Driver.h"
#include "KeyboardProtocolHandler.h"

#include "HIDCollection.h"
#include "HIDDevice.h"
#include "HIDReport.h"
#include "HIDReportItem.h"

#include <keyboard_mouse_driver.h>


#define LEFT_ALT_KEY	0x04
#define RIGHT_ALT_KEY	0x40
#define ALT_KEYS		(LEFT_ALT_KEY | RIGHT_ALT_KEY)

#define KEYBOARD_HANDLER_COOKIE_FLAG_READER		0x01
#define KEYBOARD_HANDLER_COOKIE_FLAG_DEBUGGER	0x02


#ifdef KEYBOARD_SUPPORTS_KDL
static bool sDebugKeyboardFound = false;
static size_t sDebugKeyboardReportSize = 0;
static int32 sDebuggerCommandAdded = 0;

#ifdef USB_KDL
static usb_id sDebugKeyboardPipe = 0;

static int
debug_get_keyboard_config(int argc, char **argv)
{
	set_debug_variable("_usbPipeID", (uint64)sDebugKeyboardPipe);
	set_debug_variable("_usbReportSize", (uint64)sDebugKeyboardReportSize);
	return 0;
}
#endif
#endif


//	#pragma mark -


KeyboardProtocolHandler::KeyboardProtocolHandler(HIDReport &inputReport,
	HIDReport *outputReport)
	:
	ProtocolHandler(inputReport.Device(), "input/keyboard/" DEVICE_PATH_SUFFIX
		"/", 512),
	fInputReport(inputReport),
	fOutputReport(outputReport),
	fDecoder(inputReport),
	fAppleFn(NULL),
	fAppleFnMode(2),
	fRepeatDelay(300000),
	fRepeatRate(35000),
	fCurrentRepeatDelay(B_INFINITE_TIMEOUT),
	fCurrentRepeatKey(0),
	fLastModifiers(0),
	fLastKeys(NULL),
	fHasReader(0),
	fHasDebugReader(false)
{
	mutex_init(&fLock, DEVICE_PATH_SUFFIX " keyboard");
	memset(fRemappedKeys, 0, sizeof(fRemappedKeys));

	// Optional driver setting in ~/config/settings/kernel/drivers/hid:
	//   apple_fn_mode 0  -> disabled (legacy F1..F12 only)
	//   apple_fn_mode 1  -> media/brightness by default, Fn+F1..F12 for F-keys
	//   apple_fn_mode 2  -> F1..F12 by default, Fn+F1..F12 for media (default)
	void* settings = load_driver_settings("hid");
	if (settings != NULL) {
		const char* value = get_driver_parameter(settings, "apple_fn_mode",
			NULL, NULL);
		if (value != NULL) {
			long mode = strtol(value, NULL, 10);
			if (mode >= 0 && mode <= 2)
				fAppleFnMode = (uint8)mode;
		}
		unload_driver_settings(settings);
	}

	// find modifiers and keys
	bool debugUsable = false;

	for (uint32 i = 0; i < inputReport.CountItems(); i++) {
		HIDReportItem *item = inputReport.ItemAt(i);
		if (!item->HasData())
			continue;

		// Apple Vendor Top Case "Keyboard Fn" key (usage page 0x00ff, usage 0x0003)
		if (item->UsagePage() == 0x00ff && item->UsageID() == 0x0003) {
			fAppleFn = item;
			continue;
		}

		if (item->UsagePage() == B_HID_USAGE_PAGE_KEYBOARD
			|| item->UsagePage() == B_HID_USAGE_PAGE_CONSUMER
			|| item->UsagePage() == B_HID_USAGE_PAGE_BUTTON) {
			TRACE("keyboard item with usage %" B_PRIx32 "\n",
				item->Usage());

			debugUsable = true;
		}
	}

#ifdef KEYBOARD_SUPPORTS_KDL
	if (!sDebugKeyboardFound && debugUsable) {
		// It's a keyboard, not just some additional buttons, set up the kernel
		// debugger info here so that it is ready on panics or crashes that
		// don't go through the emergency keys. If we also found LEDs we assume
		// it is a full sized keyboard and discourage further setting the info.
#ifdef USB_KDL
		sDebugKeyboardPipe = fInputReport.Device()->InterruptPipe();
#endif
		sDebugKeyboardReportSize =
			fInputReport.Parser()->MaxReportSize(HID_REPORT_TYPE_INPUT);
		if (outputReport != NULL)
			sDebugKeyboardFound = true;
	}
#endif

	TRACE("keyboard device with %" B_PRIu32 " keys and %" B_PRIu32
		" modifiers\n", fDecoder.KeyCount(), fDecoder.ModifierCount());
	TRACE("input report: %u; output report: %u\n", inputReport.ID(),
		outputReport != NULL ? outputReport->ID() : 255);

	fLastKeys = (uint32 *)malloc(fDecoder.KeyCount() * sizeof(uint32));
	if (fLastKeys == NULL) {
		fStatus = B_NO_MEMORY;
		return;
	}

	memset(fLastKeys, 0, fDecoder.KeyCount() * sizeof(uint32));

	// find leds if we have an output report
	for (uint32 i = 0; i < MAX_LEDS; i++)
		fLEDs[i] = NULL;

	if (outputReport != NULL) {
		for (uint32 i = 0; i < outputReport->CountItems(); i++) {
			HIDReportItem *item = outputReport->ItemAt(i);
			if (!item->HasData())
				continue;

			// the led item array is identity mapped with what we get from
			// the input_server for the set-leds command
			if (item->UsagePage() == B_HID_USAGE_PAGE_LED) {
				switch (item->UsageID()) {
					case B_HID_UID_LED_NUM_LOCK:
						fLEDs[0] = item;
						break;
					case B_HID_UID_LED_CAPS_LOCK:
						fLEDs[1] = item;
						break;
					case B_HID_UID_LED_SCROLL_LOCK:
						fLEDs[2] = item;
						break;
				}
			}
		}
	}

#ifdef KEYBOARD_SUPPORTS_KDL
	if (atomic_add(&sDebuggerCommandAdded, 1) == 0) {
#ifdef USB_KDL
		add_debugger_command("get_usb_keyboard_config",
			&debug_get_keyboard_config,
			"Gets the required config of the USB keyboard");
#endif
	}
#endif
}


KeyboardProtocolHandler::~KeyboardProtocolHandler()
{
	free(fLastKeys);

#ifdef KEYBOARD_SUPPORTS_KDL
	if (atomic_add(&sDebuggerCommandAdded, -1) == 1) {
#ifdef USB_KDL
		remove_debugger_command("get_usb_keyboard_config",
			&debug_get_keyboard_config);
#endif
	}
#endif

	mutex_destroy(&fLock);
}


void
KeyboardProtocolHandler::AddHandlers(HIDDevice &device,
	HIDCollection &collection, ProtocolHandler *&handlerList)
{
	bool handled = false;
	switch (collection.UsagePage()) {
		case B_HID_USAGE_PAGE_GENERIC_DESKTOP:
		{
			switch (collection.UsageID()) {
				case B_HID_UID_GD_KEYBOARD:
				case B_HID_UID_GD_KEYPAD:
#if 0
				// This is not specific enough to deserve a keyboard device on
				// its own (some mice have one such descriptor, for example).
				// If your keyboard uses this, do a more extensive check of
				// the descriptor to make sure there actually are keys in it.
				case B_HID_UID_GD_SYSTEM_CONTROL:
#endif
					handled = true;
			}

			break;
		}

		case B_HID_USAGE_PAGE_CONSUMER:
		{
			switch (collection.UsageID()) {
				case B_HID_UID_CON_CONSUMER_CONTROL:
					handled = true;
			}

			break;
		}
	}

	if (!handled) {
		TRACE("collection not a supported keyboard subset\n");
		return;
	}

	HIDParser &parser = device.Parser();
	uint32 maxReportCount = parser.CountReports(HID_REPORT_TYPE_INPUT);
	if (maxReportCount == 0)
		return;

	uint32 inputReportCount = 0;
	HIDReport *inputReports[maxReportCount];
	collection.BuildReportList(HID_REPORT_TYPE_INPUT, inputReports,
		inputReportCount);

	TRACE("input report count: %" B_PRIu32 "\n", inputReportCount);

	for (uint32 i = 0; i < inputReportCount; i++) {
		HIDReport *inputReport = inputReports[i];

//		bool mayHaveOutput = false;
		bool foundKeyboardUsage = false;
		for (uint32 j = 0; j < inputReport->CountItems(); j++) {
			HIDReportItem *item = inputReport->ItemAt(j);
			if (!item->HasData())
				continue;

			if (KeyboardReportDecoder::IsKeyItem(*item)
				|| KeyboardReportDecoder::IsModifier(*item)) {
				// found at least one item with a keyboard usage or with
				// a consumer/button usage that is handled like a key.
				// Consumer usages come as an array of usage codes or as
				// a bitmap with one bit per usage.
//				mayHaveOutput = item->UsagePage() == B_HID_USAGE_PAGE_KEYBOARD;
				foundKeyboardUsage = true;
				break;
			}
		}

		if (!foundKeyboardUsage)
			continue;

		bool foundOutputReport = false;
		HIDReport *outputReport = NULL;
		do {
			// try to find the led output report
			maxReportCount =  parser.CountReports(HID_REPORT_TYPE_OUTPUT);
			if (maxReportCount == 0)
				break;

			uint32 outputReportCount = 0;
			HIDReport *outputReports[maxReportCount];
			collection.BuildReportList(HID_REPORT_TYPE_OUTPUT,
				outputReports, outputReportCount);

			for (uint32  j = 0; j < outputReportCount; j++) {
				outputReport = outputReports[j];

				for (uint32 k = 0; k < outputReport->CountItems(); k++) {
					HIDReportItem *item = outputReport->ItemAt(k);
					if (item->UsagePage() == B_HID_USAGE_PAGE_LED) {
						foundOutputReport = true;
						break;
					}
				}

				if (foundOutputReport)
					break;
			}
		} while (false);

		ProtocolHandler *newHandler = new(std::nothrow) KeyboardProtocolHandler(
			*inputReport, foundOutputReport ? outputReport : NULL);
		if (newHandler == NULL) {
			TRACE("failed to allocated keyboard protocol handler\n");
			continue;
		}

		newHandler->SetNextHandler(handlerList);
		handlerList = newHandler;
	}
}


status_t
KeyboardProtocolHandler::Open(uint32 flags, uint32 *cookie)
{
	status_t status = ProtocolHandler::Open(flags, cookie);
	if (status != B_OK) {
		TRACE_ALWAYS("keyboard device failed to open: %s\n",
			strerror(status));
		return status;
	}

	if (Device()->OpenCount() == 1) {
		fCurrentRepeatDelay = B_INFINITE_TIMEOUT;
		fCurrentRepeatKey = 0;
	}

	return B_OK;
}


status_t
KeyboardProtocolHandler::Close(uint32 *cookie)
{
	if ((*cookie & KEYBOARD_HANDLER_COOKIE_FLAG_DEBUGGER) != 0)
		fHasDebugReader = false;
	if ((*cookie & KEYBOARD_HANDLER_COOKIE_FLAG_READER) != 0)
		atomic_and(&fHasReader, 0);

	return ProtocolHandler::Close(cookie);
}


status_t
KeyboardProtocolHandler::Control(uint32 *cookie, uint32 op, void *buffer,
	size_t length)
{
	switch (op) {
		case B_GET_DEVICE_NAME:
		{
			const char name[] = DEVICE_NAME" Keyboard";
			return IOGetDeviceName(name,buffer,length);
		}

		case KB_READ:
		{
			if (*cookie == 0) {
				if (atomic_or(&fHasReader, 1) != 0)
					return B_BUSY;

				// We're the first, so we become the only reader
				*cookie = KEYBOARD_HANDLER_COOKIE_FLAG_READER;
			}

			while (true) {
				MutexLocker locker(fLock);

				bigtime_t enterTime = system_time();
				while (RingBufferReadable() == 0) {
					status_t result = _ReadReport(fCurrentRepeatDelay, cookie);
					if (result != B_OK && result != B_TIMED_OUT)
						return result;

					if (!Device()->IsOpen())
						return B_ERROR;

					if (RingBufferReadable() == 0 && fCurrentRepeatKey != 0
						&& system_time() - enterTime > fCurrentRepeatDelay) {
						// this case is for handling key repeats, it means no
						// interrupt transfer has happened or it didn't produce
						// any new key events, but a repeated key down is due
						_WriteKey(fCurrentRepeatKey, true);

						// the next timeout is reduced to the repeat_rate
						fCurrentRepeatDelay = fRepeatRate;
						break;
					}
				}

				if (fHasDebugReader
					&& (*cookie & KEYBOARD_HANDLER_COOKIE_FLAG_DEBUGGER)
						== 0) {
					// Handover buffer to the debugger instead
					locker.Unlock();
					snooze(25000);
					continue;
				}

				if (!IS_USER_ADDRESS(buffer))
					return B_BAD_ADDRESS;

				// process what is in the ring_buffer, it could be written
				// there because we handled an interrupt transfer or because
				// we wrote the current repeat key
				return RingBufferRead(buffer, sizeof(raw_key_info));
			}
		}

		case KB_SET_LEDS:
		{
			uint8 ledData[4];
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(ledData, buffer, sizeof(ledData)) != B_OK) {
				return B_BAD_ADDRESS;
			}
			return _SetLEDs(ledData);
		}

		case KB_SET_KEY_REPEAT_RATE:
		{
			int32 repeatRate;
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(&repeatRate, buffer, sizeof(repeatRate))
					!= B_OK) {
				return B_BAD_ADDRESS;
			}

			// a negative rate would make the interval 0 or negative
			if (repeatRate <= 0 || repeatRate > 1000000)
				return B_BAD_VALUE;

			fRepeatRate = 10000000 / repeatRate;
			return B_OK;
		}

		case KB_GET_KEY_REPEAT_RATE:
		{
			int32 repeatRate = 10000000 / fRepeatRate;
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(buffer, &repeatRate, sizeof(repeatRate))
					!= B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;
		}

		case KB_SET_KEY_REPEAT_DELAY:
		{
			bigtime_t repeatDelay;
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(&repeatDelay, buffer, sizeof(repeatDelay))
					!= B_OK) {
				return B_BAD_ADDRESS;
			}
			if (repeatDelay < 0)
				return B_BAD_VALUE;
			fRepeatDelay = repeatDelay;
			return B_OK;
		}

		case KB_GET_KEY_REPEAT_DELAY:
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(buffer, &fRepeatDelay, sizeof(fRepeatDelay))
					!= B_OK) {
				return B_BAD_ADDRESS;
			}
			return B_OK;

		case KB_SET_DEBUG_READER:
#ifdef KEYBOARD_SUPPORTS_KDL
			if (fHasDebugReader)
				return B_BUSY;

			*cookie |= KEYBOARD_HANDLER_COOKIE_FLAG_DEBUGGER;
			fHasDebugReader = true;
			return B_OK;
#else
			return B_NOT_SUPPORTED;
#endif
	}

	TRACE_ALWAYS("keyboard device unhandled control 0x%08" B_PRIx32 "\n", op);
	return B_ERROR;
}


void
KeyboardProtocolHandler::_WriteKey(uint32 key, bool down)
{
	raw_key_info info;
	info.keycode = key;
	info.is_keydown = down;
	info.timestamp = system_time();
	RingBufferWrite(&info, sizeof(raw_key_info));
}


status_t
KeyboardProtocolHandler::_SetLEDs(uint8 *data)
{
	if (fOutputReport == NULL || fOutputReport->Device()->IsRemoved())
		return B_ERROR;

	for (uint32 i = 0; i < MAX_LEDS; i++) {
		if (fLEDs[i] == NULL)
			continue;

		fLEDs[i]->SetData(data[i]);
	}

	return fOutputReport->SendReport();
}


status_t
KeyboardProtocolHandler::_ReadReport(bigtime_t timeout, uint32 *cookie)
{
	status_t result = fInputReport.WaitForReport(timeout);
	if (result != B_OK) {
		if (fInputReport.Device()->IsRemoved()) {
			TRACE("device has been removed\n");
			return B_ERROR;
		}

		if (result == B_INTERRUPTED)
			return result;
		if ((*cookie & PROTOCOL_HANDLER_COOKIE_FLAG_CLOSED) != 0)
			return B_FILE_ERROR;

		if (result != B_TIMED_OUT && result != B_BUSY) {
			// we expect timeouts as we do repeat key handling this way,
			// "busy" happens when other reports come in on the same endpoint
			TRACE_ALWAYS("error waiting for report: %s\n", strerror(result));
		}

		// signal that we simply want to try again
		return B_OK;
	}

	TRACE("got keyboard input report\n");

	fDecoder.DecodeReport();
	uint8 modifiers = fDecoder.Modifiers();

	bool appleFnPressed = false;
	if (fAppleFn != NULL && fAppleFn->Extract() == B_OK && fAppleFn->Valid())
		appleFnPressed = fAppleFn->Data() != 0;

	fInputReport.DoneProcessing();

	static const uint32 kModifierTable[] = {
		KEY_ControlL,
		KEY_ShiftL,
		KEY_AltL,
		KEY_WinL,
		KEY_ControlR,
		KEY_ShiftR,
		KEY_AltR,
		KEY_WinR
	};

	// find modifier changes and push them into the buffer
	uint8 modifierChange = fLastModifiers ^ modifiers;
	for (uint8 i = 0; modifierChange; i++, modifierChange >>= 1) {
		if (modifierChange & 1)
			_WriteKey(kModifierTable[i], (modifiers >> i) & 1);
	}

	fLastModifiers = modifiers;

	if (fDecoder.PhantomState()) {
		// no valid key information is present in this state and we don't
		// want to overwrite our last buffer as otherwise we generate
		// spurious key ups now and spurious key downs when leaving the
		// phantom state again
		return B_OK;
	}

	static bool sysReqPressed = false;

	bool keyDown = false;
	uint32 current[MAX_KEYS];
	uint32 keyCount = fDecoder.KeyCount();
	if (keyCount > MAX_KEYS)
		keyCount = MAX_KEYS;
	memcpy(current, fLastKeys, keyCount * sizeof(uint32));
	for (int32 twice = 0; twice < 2; twice++) {
		for (size_t i = 0; i < keyCount; i++) {
			uint32 usage = current[i];
			uint16 usageID = KeyboardReportDecoder::UsageID(usage);
			HIDReportItem *item = fDecoder.KeyItem(i);
			if (usage == 0 || (usageID == 1 && item != NULL
				&& item->UsagePage() == B_HID_USAGE_PAGE_KEYBOARD))
				continue;

			bool found = false;
			for (size_t j = 0; j < keyCount; j++) {
				uint32 other = (twice == 0)
					? fDecoder.KeyUsage(j) : fLastKeys[j];
				if (other == usage) {
					found = true;
					break;
				}
			}

			if (found)
				continue;

			// a change occured
			uint32 key = 0;
			if (KeyboardReportDecoder::UsagePage(usage)
					== B_HID_USAGE_PAGE_KEYBOARD) {
				bool remapped = false;
				if (fAppleFn != NULL && fAppleFnMode != 0) {
					if (!keyDown) {
						for (uint32 r = 0; r < MAX_REMAPPED; r++) {
							if (fRemappedKeys[r].hidCode == usageID) {
								key = fRemappedKeys[r].emittedKey;
								fRemappedKeys[r].hidCode = 0;
								fRemappedKeys[r].emittedKey = 0;
								remapped = true;
								break;
							}
						}
					} else {
						uint32 mapped = _MapAppleKey(usageID,
							appleFnPressed, fAppleFnMode);
						if (mapped != 0) {
							for (uint32 r = 0; r < MAX_REMAPPED; r++) {
								if (fRemappedKeys[r].hidCode == 0
									|| fRemappedKeys[r].hidCode == usageID) {
									fRemappedKeys[r].hidCode = usageID;
									fRemappedKeys[r].emittedKey = mapped;
									key = mapped;
									remapped = true;
									break;
								}
							}
						}
					}
				}

				if (!remapped)
					key = KeyboardReportDecoder::HaikuKeyCode(usage);

				if (key == B_PAUSE_KEY && (modifiers & ALT_KEYS) != 0)
					key = KEY_Break;
				else if (key == 0xe && (modifiers & ALT_KEYS) != 0) {
					key = KEY_SysRq;
					sysReqPressed = keyDown;
				} else if (sysReqPressed && keyDown
					&& usageID >= 4 && usageID <= 29
					&& (fLastModifiers & ALT_KEYS) != 0) {
					// Alt-SysReq+letter was pressed
#ifdef KEYBOARD_SUPPORTS_KDL
#ifdef USB_KDL
					sDebugKeyboardPipe
						= fInputReport.Device()->InterruptPipe();
#endif
					sDebugKeyboardReportSize
						= fInputReport.Parser()->MaxReportSize(HID_REPORT_TYPE_INPUT);
#endif

					char letter = usageID - 4 + 'a';

					if (debug_emergency_key_pressed(letter)) {
						// we probably have lost some keys, so reset our key
						// state
						sysReqPressed = false;
						continue;
					}
				}
			}

			if (key == 0) {
				// unmapped normal key or consumer/button key
				key = KeyboardReportDecoder::HaikuKeyCode(usage);
			}

			_WriteKey(key, keyDown);

			if (keyDown) {
				// repeat handling
				fCurrentRepeatKey = key;
				fCurrentRepeatDelay = fRepeatDelay;
			} else {
				// cancel the repeats if they are for this key
				if (fCurrentRepeatKey == key) {
					fCurrentRepeatDelay = B_INFINITE_TIMEOUT;
					fCurrentRepeatKey = 0;
				}
			}
		}

		for (size_t i = 0; i < keyCount; i++)
			current[i] = fDecoder.KeyUsage(i);
		keyDown = true;
	}

	memcpy(fLastKeys, current, keyCount * sizeof(uint32));
	return B_OK;
}


/*static*/ uint32
KeyboardProtocolHandler::_MapAppleKey(uint16 hidCode, bool fnPressed,
	uint8 fnMode)
{
	// Mode 1 (macOS style): media/brightness by default, Fn for F1..F12.
	// Mode 2 (default): F1..F12 by default, Fn for media/brightness.
	bool emitMedia = (fnMode == 1) ? !fnPressed : fnPressed;
	if (emitMedia) {
		switch (hidCode) {
			case 0x3a:	// F1: display brightness down
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_DISPLAY_BRIGHTNESS_DECREMENT;
			case 0x3b:	// F2: display brightness up
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_DISPLAY_BRIGHTNESS_INCREMENT;
			case 0x3e:	// F5: keyboard backlight down
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_KEYBOARD_BRIGHTNESS_DECREMENT;
			case 0x3f:	// F6: keyboard backlight up
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_KEYBOARD_BRIGHTNESS_INCREMENT;
			case 0x40:	// F7: previous track
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_SCAN_PREVIOUS_TRACK;
			case 0x41:	// F8: play/pause
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_PLAY_PAUSE;
			case 0x42:	// F9: next track
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_SCAN_NEXT_TRACK;
			case 0x43:	// F10: mute
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_MUTE;
			case 0x44:	// F11: volume down
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_VOLUME_DECREMENT;
			case 0x45:	// F12: volume up
				return (B_HID_USAGE_PAGE_CONSUMER << 16)
					| B_HID_UID_CON_VOLUME_INCREMENT;
			default:
				break;
		}
	}

	if (!fnPressed)
		return 0;

	// Fn + navigation / editing keys missing from compact Apple keyboards
	switch (hidCode) {
		case 0x2a:	// Fn+Backspace -> Delete
			return 0x34;
		case 0x28:	// Fn+Enter -> Insert
			return 0x1f;
		case 0x52:	// Fn+Up -> Page Up
			return 0x21;
		case 0x51:	// Fn+Down -> Page Down
			return 0x36;
		case 0x50:	// Fn+Left -> Home
			return 0x20;
		case 0x4f:	// Fn+Right -> End
			return 0x35;
		default:
			return 0;
	}
}
