/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 *
 * Apple USB Wellspring (BCM5974) multitouch trackpad handler for usb_hid.
 * Hardware product IDs, packet offsets, coordinate limits and mode-switch
 * control requests were checked against Linux's drivers/input/mouse/bcm5974.c;
 * no code was taken from Linux.
 */


#include "Driver.h"
#include "AppleTouchpadProtocolHandler.h"
#include "HIDDevice.h"

#include <ByteOrder.h>
#include <kernel.h>
#include <stdlib.h>
#include <string.h>
#include <usb/USB_hid.h>
#include <util/AutoLock.h>


static const uint16 kVendorApple = 0x05ac;

// Calibration target width matching movement_maker's SYN_WIDTH (4100)
static const uint32 kTargetWidth = 4100;

// Physical width of the pad in tenths of a millimetre. With it, movement_maker
// moves the pointer by the distance the finger moved (and ignores a wobbling
// finger) instead of by the part of the pad it crossed, which suits the
// small steps of 125 Hz reports. The glass trackpads of these MacBooks are
// about 104 mm wide (the size hint libinput uses for Apple USB touchpads is
// 104x75 mm); the packets do not tell.
static const uint16 kPhysicalWidth = 1040;

// Maximum fingers per hardware packet
static const uint32 kMaxRawFingers = APPLE_TP_MAX_RAW_FINGERS;

// Palm rejection thresholds on Wellspring tool_major / touch_major (max 2048).
// Keep the main pad threshold conservative so hard-pressed clickpad fingers
// are never dropped; contacts near the outer left/right 8% edge use stricter
// thresholds so resting palms or thumb bases do not trigger false contacts.
static const int16 kPalmToolMajorThreshold = 1500;
static const int16 kEdgePalmToolMajorThreshold = 1100;
static const int16 kEdgePalmTouchMajorThreshold = 1000;
static const int32 kEdgePalmZonePercent = 8;

// Coalesce pure mid-gesture motion packets to ~125 Hz (matching
// MouseInputDevice's transfer rate) so movement_maker gets smooth, full-rate
// deltas and accurate inertial scroll velocity estimates.
static const bigtime_t kMinMotionInterval = 8000;

enum wellspring_type {
	WELLSPRING_TYPE2 = 0,
	WELLSPRING_TYPE3 = 1,
	WELLSPRING_TYPE4 = 2,
};

struct wellspring_format {
	uint8	endpoint;
	uint16	headerSize, buttonOffset, fingerSize, fingerDelta, packetSize;
	uint8	modeMsgSize;
	uint16	modeReqValue, modeReqIndex;
	uint8	modeSwitchIndex, modeEnableByte, modeDisableByte;
};

struct wellspring_config {
	uint16			productAnsi, productIso, productJis;
	wellspring_type	type;
	int16			xMin, xMax, yMin, yMax;
};

// Per-generation packet layout and mode-switch parameters (indexed by type)
static const wellspring_format kWellspringFormats[] = {
	{ 0x81, 30, 15, 28, 0, 30 + kMaxRawFingers * 28,
		8, 0x0300, 0, 0, 0x01, 0x08 },
	{ 0x83, 38, 23, 28, 0, 38 + kMaxRawFingers * 28,
		0, 0, 0, 0, 0, 0 },
	{ 0x83, 46, 31, 30, 2, 46 + kMaxRawFingers * 30,
		2, 0x0302, 2, 1, 0x01, 0x00 },
};

// Packed little-endian finger record inside Wellspring packets
struct wellspring_finger {
	int16	origin, absX, absY, relX, relY;
	int16	toolMajor, toolMinor, orientation;
	int16	touchMajor, touchMinor, unused[2], pressure, multi;
} _PACKED;


static const wellspring_config kWellspringConfigs[] = {
	{ 0x0236, 0x0237, 0x0238, WELLSPRING_TYPE2, -4460, 5166,  -75, 6700 },
	{ 0x023f, 0x0240, 0x0241, WELLSPRING_TYPE2, -4620, 5140, -150, 6600 },
	{ 0x0242, 0x0243, 0x0244, WELLSPRING_TYPE2, -4616, 5112, -142, 5234 },
	{ 0x0245, 0x0246, 0x0247, WELLSPRING_TYPE2, -4415, 5050,  -55, 6680 },
	{ 0x0252, 0x0253, 0x0254, WELLSPRING_TYPE2, -4750, 5280, -150, 6730 },
	{ 0x0249, 0x024a, 0x024b, WELLSPRING_TYPE2, -4620, 5140, -150, 6600 },
	{ 0x024c, 0x024d, 0x024e, WELLSPRING_TYPE2, -4620, 5140, -150, 6600 },
	{ 0x0262, 0x0263, 0x0264, WELLSPRING_TYPE2, -4750, 5280, -150, 6730 },
	{ 0x0259, 0x025a, 0x025b, WELLSPRING_TYPE2, -4750, 5280, -150, 6730 },
	{ 0x0290, 0x0291, 0x0292, WELLSPRING_TYPE3, -4620, 5140, -150, 6600 },
	{ 0x0272, 0x0273, 0x0274, WELLSPRING_TYPE4, -4828, 5345, -203, 6803 },
};


AppleTouchpadProtocolHandler::AppleTouchpadProtocolHandler(HIDDevice* device,
	usb_device usbDevice, const wellspring_config& config)
	:
	ProtocolHandler(device, "input/touchpad/" DEVICE_PATH_SUFFIX "/", 0),
	fUsbDevice(usbDevice),
	fConfig(config),
	fPacketLength(0),
	fPacketStatus(B_NO_INIT),
	fHasPacket(false),
	fFrameCount(0),
	fFrameButtons(0),
	fRawContactCount(0),
	fStaleWaitElapsed(0),
	fLastEmitTime(0)
{
	mutex_init(&fLock, "apple touchpad");
	B_INITIALIZE_SPINLOCK(&fPacketLock);
	fPacketReady.Init(this, "apple touchpad packet");

	int32 rawWidth = (int32)config.xMax - (int32)config.xMin;
	int32 rawHeight = (int32)config.yMax - (int32)config.yMin;
	fScaledMaxX = kTargetWidth;
	fScaledMaxY = rawWidth > 0
		? (uint32)((int64)rawHeight * kTargetWidth / rawWidth) : 2800;

	fTracker.SetGeometry(fScaledMaxX, fScaledMaxY, 1);

	memset(&fSpecs, 0, sizeof(fSpecs));
	// fScaledMaxY gives y the resolution of x, as the width asks for
	fSpecs.width = kPhysicalWidth;
	fSpecs.areaEndX = fScaledMaxX;
	fSpecs.areaEndY = fScaledMaxY;
	fSpecs.edgeMotionWidth = max_c(fScaledMaxX * 55 / 4000, (uint32)1);
	fSpecs.realMaxPressure = 50;
	fSpecs.maxPressure = 255;

	memset(fPacket, 0, sizeof(fPacket));
	memset(fWorkPacket, 0, sizeof(fWorkPacket));
	memset(fFrame, 0, sizeof(fFrame));

	TRACE_ALWAYS("apple touchpad: type %d, ep 0x%02x, scaled %" B_PRIu32 "x%"
		B_PRIu32 "\n", (int)config.type + 2,
		kWellspringFormats[config.type].endpoint, fScaledMaxX, fScaledMaxY);
}


AppleTouchpadProtocolHandler::~AppleTouchpadProtocolHandler()
{
	if (!Device()->IsRemoved())
		SetMultitouchMode(fUsbDevice, fConfig, false);
	mutex_destroy(&fLock);
}


/*static*/ size_t
AppleTouchpadProtocolHandler::PacketSize(const wellspring_config& config)
{
	return kWellspringFormats[config.type].packetSize;
}


/*static*/ bool
AppleTouchpadProtocolHandler::MatchesDevice(uint16 vendorID, uint16 productID)
{
	if (vendorID != kVendorApple)
		return false;

	for (size_t i = 0; i < B_COUNT_OF(kWellspringConfigs); i++) {
		const wellspring_config& cfg = kWellspringConfigs[i];
		if (productID == cfg.productAnsi || productID == cfg.productIso
			|| productID == cfg.productJis) {
			return true;
		}
	}

	return false;
}


/*static*/ const wellspring_config*
AppleTouchpadProtocolHandler::Match(uint16 vendorID, uint16 productID,
	uint8 endpointAddress)
{
	if (vendorID != kVendorApple)
		return NULL;

	for (size_t i = 0; i < B_COUNT_OF(kWellspringConfigs); i++) {
		const wellspring_config& cfg = kWellspringConfigs[i];
		if ((productID == cfg.productAnsi || productID == cfg.productIso
				|| productID == cfg.productJis)
			&& kWellspringFormats[cfg.type].endpoint == endpointAddress) {
			return &cfg;
		}
	}

	return NULL;
}


/*static*/ status_t
AppleTouchpadProtocolHandler::SetMultitouchMode(usb_device device,
	const wellspring_config& config, bool enable)
{
	const wellspring_format& fmt = kWellspringFormats[config.type];
	if (fmt.modeMsgSize == 0)
		return B_OK;

	uint8 data[8];
	memset(data, 0, sizeof(data));
	size_t actualLength = 0;
	status_t status = gUSBModule->send_request(device,
		USB_REQTYPE_INTERFACE_IN | USB_REQTYPE_CLASS,
		B_USB_REQUEST_HID_GET_REPORT, fmt.modeReqValue, fmt.modeReqIndex,
		fmt.modeMsgSize, data, &actualLength);
	if (status != B_OK || actualLength != fmt.modeMsgSize) {
		TRACE_ALWAYS("apple touchpad: mode read failed: %s (len %" B_PRIuSIZE
			")\n", strerror(status), actualLength);
		return status != B_OK ? status : B_IO_ERROR;
	}

	data[fmt.modeSwitchIndex] = enable ? fmt.modeEnableByte
		: fmt.modeDisableByte;

	actualLength = 0;
	status = gUSBModule->send_request(device,
		USB_REQTYPE_INTERFACE_OUT | USB_REQTYPE_CLASS,
		B_USB_REQUEST_HID_SET_REPORT, fmt.modeReqValue, fmt.modeReqIndex,
		fmt.modeMsgSize, data, &actualLength);
	if (status != B_OK || actualLength != fmt.modeMsgSize) {
		TRACE_ALWAYS("apple touchpad: mode write failed: %s (len %" B_PRIuSIZE
			")\n", strerror(status), actualLength);
		return status != B_OK ? status : B_IO_ERROR;
	}

	return B_OK;
}


void
AppleTouchpadProtocolHandler::HandlePacket(status_t status, const uint8* data,
	size_t length)
{
	{
		InterruptsSpinLocker locker(fPacketLock);
		fPacketStatus = status;
		if (status == B_OK && data != NULL && length > 0) {
			fPacketLength = min_c(length, sizeof(fPacket));
			memcpy(fPacket, data, fPacketLength);
		} else {
			fPacketLength = 0;
		}
		fHasPacket = true;
	}

	fPacketReady.NotifyAll();
}


status_t
AppleTouchpadProtocolHandler::Control(uint32* cookie, uint32 op, void* buffer,
	size_t length)
{
	switch (op) {
		case B_GET_DEVICE_NAME:
			return IOGetDeviceName("Apple Wellspring Touchpad", buffer,
				length);

		case MS_IS_TOUCHPAD:
			if (buffer == NULL)
				return B_OK;
			if (length < sizeof(fSpecs))
				return B_BUFFER_OVERFLOW;
			if (!IS_USER_ADDRESS(buffer))
				return B_BAD_ADDRESS;
			return user_memcpy(buffer, &fSpecs, sizeof(fSpecs));

		case MS_READ_TOUCHPAD:
		{
			touchpad_read read;
			memset(&read, 0, sizeof(read));
			if (length < sizeof(touchpad_read))
				return B_BUFFER_OVERFLOW;
			if (!IS_USER_ADDRESS(buffer)
				|| user_memcpy(&read.timeout,
					&((touchpad_read*)buffer)->timeout,
					sizeof(bigtime_t)) != B_OK) {
				return B_BAD_ADDRESS;
			}

			read.event = MS_READ_TOUCHPAD;

			mutex_lock(&fLock);
			status_t status = _ReadMovement(&read.u.touchpad, read.timeout,
				cookie);
			mutex_unlock(&fLock);
			if (status != B_OK)
				return status;

			if (user_memcpy(buffer, &read, sizeof(read)) != B_OK)
				return B_BAD_ADDRESS;
			return B_OK;
		}

		case MS_NUM_EVENTS:
			if (Device()->IsRemoved())
				return B_DEV_NOT_READY;
			return 0;
	}

	return B_DEV_INVALID_IOCTL;
}


bool
AppleTouchpadProtocolHandler::_ConsumePendingPacket(status_t& packetStatus,
	size_t& packetLength, bool& gotPacket)
{
	InterruptsSpinLocker locker(fPacketLock);
	if (!fHasPacket)
		return false;

	packetStatus = fPacketStatus;
	packetLength = fPacketLength;
	if (packetStatus == B_OK && packetLength > 0) {
		memcpy(fWorkPacket, fPacket, packetLength);
		gotPacket = true;
	}
	fHasPacket = false;
	return true;
}


status_t
AppleTouchpadProtocolHandler::_ReadMovement(touchpad_movement* movement,
	bigtime_t timeout, uint32* cookie)
{
	bigtime_t now = system_time();
	bigtime_t deadline = timeout < 0 || timeout >= B_INFINITE_TIMEOUT - now
		? B_INFINITE_TIMEOUT : now + timeout;

	while (true) {
		if (Device()->IsRemoved())
			return B_DEV_NOT_READY;
		if ((*cookie & PROTOCOL_HANDLER_COOKIE_FLAG_CLOSED) != 0)
			return B_FILE_ERROR;

		if (fTracker.PopPendingMovement(movement))
			return B_OK;

		// Contacts rejected as palms count too: their history must expire
		// like that of fingers, or the next touch there is taken for a palm.
		bool contactsDown = fTracker.HasActiveContacts()
			|| fRawContactCount != 0;
		if (!contactsDown)
			fStaleWaitElapsed = 0;

		size_t packetLength = 0;
		status_t packetStatus = B_ERROR;
		bool gotPacket = false;
		bool staleExpired = false;

		// Consume any packet that already completed while no reader was
		// waiting (e.g. after a previous read timed out or was interrupted).
		if (!_ConsumePendingPacket(packetStatus, packetLength, gotPacket)) {
			now = system_time();
			bigtime_t wait = deadline == B_INFINITE_TIMEOUT
				? B_INFINITE_TIMEOUT : max_c(deadline - now, (bigtime_t)0);
			bigtime_t staleRemaining = max_c(
				kTouchpadStaleContactTimeout - fStaleWaitElapsed, (bigtime_t)0);
			bool mayGoStale = contactsDown
				&& (wait == B_INFINITE_TIMEOUT || wait >= staleRemaining);
			if (mayGoStale)
				wait = staleRemaining;

			ConditionVariableEntry entry;
			fPacketReady.Add(&entry);

			if (!_ConsumePendingPacket(packetStatus, packetLength, gotPacket)) {
				status_t status = Device()->MaybeScheduleTransfer(NULL);
				if (status != B_OK) {
					if (status == B_DEV_NOT_READY || status == ENODEV)
						return B_DEV_NOT_READY;
					snooze(10000);
					continue;
				}

				bigtime_t waitStart = system_time();
				status = entry.Wait(B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT, wait);
				if (status == B_TIMED_OUT || status == B_WOULD_BLOCK) {
					if (!mayGoStale) {
						if (contactsDown) {
							fStaleWaitElapsed += max_c(
								system_time() - waitStart, (bigtime_t)0);
						}
						return B_TIMED_OUT;
					}
					staleExpired = true;
					fStaleWaitElapsed = 0;
					fFrameCount = 0;
					fFrameButtons = 0;
				} else if (status == B_INTERRUPTED) {
					return status;
				} else if (status != B_OK) {
					snooze(10000);
					continue;
				} else {
					_ConsumePendingPacket(packetStatus, packetLength,
						gotPacket);
				}
			}
		}

		if (gotPacket) {
			fStaleWaitElapsed = 0;
			if (!_ParsePacket(fWorkPacket, packetLength))
				continue;
		} else if (staleExpired) {
			// Active wait reached stale timeout with contacts down: release.
			fFrameCount = 0;
			fFrameButtons = 0;
			fRawContactCount = 0;
		} else {
			if (packetStatus == B_CANCELED)
				continue;
			snooze(10000);
			continue;
		}

		int count = fTracker.AssignSlotsByProximity(fFrame, fFrameCount);
		fFrameCount = 0;

		bool immediate = false;
		if (!fTracker.ProcessFrame(count, fFrameButtons, movement, &immediate))
			continue;

		if (!immediate) {
			const touchpad_movement& last = fTracker.LastMovement();
			bool stateChanged = movement->buttons != last.buttons
				|| movement->fingerWidth != last.fingerWidth
				|| movement->fingers != last.fingers;
			bigtime_t emitNow = system_time();
			if (!stateChanged && emitNow - fLastEmitTime < kMinMotionInterval)
				continue;

			fLastEmitTime = emitNow;
		}

		fTracker.CommitMovement(*movement);
		return B_OK;
	}
}


bool
AppleTouchpadProtocolHandler::_ParsePacket(const uint8* data, size_t length)
{
	const wellspring_format& format = kWellspringFormats[fConfig.type];
	if (length < format.headerSize
		|| (length - format.headerSize) % format.fingerSize != 0) {
		return false;
	}

	fFrameCount = 0;
	fFrameButtons = (data[format.buttonOffset] != 0)
		? TOUCHPAD_BUTTON_LEFT : 0;

	size_t rawCount = (length - format.headerSize) / format.fingerSize;
	int32 rawWidth = (int32)fConfig.xMax - (int32)fConfig.xMin;
	int32 rawHeight = (int32)fConfig.yMax - (int32)fConfig.yMin;
	if (rawWidth <= 0 || rawHeight <= 0)
		return false;

	const uint8* base = data + format.headerSize + format.fingerDelta;
	int32 edgeMargin = rawWidth * kEdgePalmZonePercent / 100;

	apple_raw_contact candidates[APPLE_TP_MAX_RAW_FINGERS];
	uint32 candidateCount = 0;

	for (size_t i = 0; i < rawCount; i++) {
		if (candidateCount >= APPLE_TP_MAX_RAW_FINGERS)
			break;

		const uint8* record = base + i * format.fingerSize;
		if (record + sizeof(wellspring_finger) > data + length)
			break;

		wellspring_finger finger;
		memcpy(&finger, record, sizeof(finger));

		int16 touchMajor = (int16)B_LENDIAN_TO_HOST_INT16(finger.touchMajor);
		if (touchMajor <= 0)
			continue;

		int16 toolMajor = (int16)B_LENDIAN_TO_HOST_INT16(finger.toolMajor);
		if (toolMajor > kPalmToolMajorThreshold)
			continue;

		int32 rawX = (int16)B_LENDIAN_TO_HOST_INT16(finger.absX);
		int32 rawY = (int16)B_LENDIAN_TO_HOST_INT16(finger.absY);

		rawX = min_c(max_c(rawX, (int32)fConfig.xMin), (int32)fConfig.xMax)
			- (int32)fConfig.xMin;
		rawY = min_c(max_c(rawY, (int32)fConfig.yMin), (int32)fConfig.yMax)
			- (int32)fConfig.yMin;

		apple_raw_contact& cand = candidates[candidateCount++];
		cand.x = rawX;
		cand.y = rawY;
		cand.isEdgePalm = (rawX < edgeMargin || rawX > rawWidth - edgeMargin)
			&& (toolMajor > kEdgePalmToolMajorThreshold
				|| touchMajor > kEdgePalmTouchMajorThreshold);
	}

	// Match current raw contacts to the previous frame by proximity so each
	// contact's palm-vs-finger classification is latched once on touch-down
	// and never flickers mid-gesture if a finger presses harder near an edge.
	bool prevUsed[APPLE_TP_MAX_RAW_FINGERS];
	bool candMatched[APPLE_TP_MAX_RAW_FINGERS];
	memset(prevUsed, 0, sizeof(prevUsed));
	memset(candMatched, 0, sizeof(candMatched));

	int64 maxMatchDist = rawWidth / 6;
	int64 maxMatchDistSq = maxMatchDist * maxMatchDist;

	while (true) {
		int bestPrev = -1;
		int bestCand = -1;
		int64 bestDistSq = maxMatchDistSq;

		for (uint32 p = 0; p < fRawContactCount; p++) {
			if (prevUsed[p])
				continue;
			for (uint32 c = 0; c < candidateCount; c++) {
				if (candMatched[c])
					continue;
				int64 dx = (int64)candidates[c].x - fRawContacts[p].x;
				int64 dy = (int64)candidates[c].y - fRawContacts[p].y;
				int64 distSq = dx * dx + dy * dy;
				if (distSq <= bestDistSq) {
					bestDistSq = distSq;
					bestPrev = (int)p;
					bestCand = (int)c;
				}
			}
		}

		if (bestPrev < 0)
			break;

		prevUsed[bestPrev] = true;
		candMatched[bestCand] = true;
		candidates[bestCand].isEdgePalm = fRawContacts[bestPrev].isEdgePalm;
	}

	memcpy(fRawContacts, candidates,
		candidateCount * sizeof(apple_raw_contact));
	fRawContactCount = candidateCount;

	for (uint32 i = 0; i < candidateCount; i++) {
		if (candidates[i].isEdgePalm)
			continue;
		if (fFrameCount >= HID_TOUCHPAD_MAX_CONTACTS)
			break;

		// Wellspring raw Y already increases upwards, matching movement_maker.
		touchpad_contact& c = fFrame[fFrameCount++];
		c.id = 0;
		c.x = (uint32)((int64)candidates[i].x * fScaledMaxX / rawWidth);
		c.y = (uint32)((int64)candidates[i].y * fScaledMaxY / rawHeight);
	}

	return true;
}
