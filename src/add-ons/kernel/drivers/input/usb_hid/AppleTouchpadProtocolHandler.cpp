/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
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

// Maximum fingers per hardware packet
static const uint32 kMaxRawFingers = 16;

// Palm rejection threshold on Wellspring tool_major (max 2048)
static const int16 kPalmToolMajorThreshold = 1500;

// Release contacts if no packet arrives within this interval
static const bigtime_t kStaleContactTimeout = 100000;

// Coalesce pure mid-gesture motion packets to ~62 Hz (matching PS/2 Synaptics)
// so movement_maker and MouseDevice::_ComputeAcceleration receive normal-sized
// per-event deltas instead of tiny 125-250 Hz steps.
static const bigtime_t kMinMotionInterval = 16000;

// Pressure value expected by movement_maker for active touches
static const uint8 kContactPressure = 40;

// Maximum duration of a two- or three-finger tap
static const bigtime_t kMultiFingerTapTimeout = 250000;

// Movement threshold for switching the dragged anchor finger while clicked
static const int32 kAnchorSwitchMovement = 3;

#define BUTTON_LEFT		0x01
#define BUTTON_RIGHT	0x02
#define BUTTON_MIDDLE	0x04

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

// Per-generation packet layout and mode-switch parameters (indexed by wellspring_type)
static const wellspring_format kWellspringFormats[] = {
	{ 0x81, 30, 15, 28, 0, 30 + kMaxRawFingers * 28, 8, 0x0300, 0, 0, 0x01, 0x08 },
	{ 0x83, 38, 23, 28, 0, 38 + kMaxRawFingers * 28, 0, 0, 0, 0, 0, 0 },
	{ 0x83, 46, 31, 30, 2, 46 + kMaxRawFingers * 30, 2, 0x0302, 2, 1, 0x01, 0x00 },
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


static int32
pull_towards(int32 error, int32 movement)
{
	int32 limit = abs(movement) / 2;
	return min_c(max_c(error, -limit), limit);
}


AppleTouchpadProtocolHandler::AppleTouchpadProtocolHandler(HIDDevice* device,
	const wellspring_config& config)
	:
	ProtocolHandler(device, "input/touchpad/" DEVICE_PATH_SUFFIX "/", 0),
	fConfig(config), fPacketLength(0), fPacketStatus(B_NO_INIT),
	fHasPacket(false), fFrameCount(0), fFrameButtons(0), fFingerMask(0),
	fLastFingerMask(0), fPositionX(0), fPositionY(0), fLastReportTime(0),
	fLastEmitTime(0), fAnchor(-1), fReanchor(false), fHasQueuedMovement(false)
{
	mutex_init(&fLock, "apple touchpad");
	B_INITIALIZE_SPINLOCK(&fPacketLock);
	fPacketReady.Init(this, "apple touchpad packet");

	int32 rawWidth = (int32)config.xMax - (int32)config.xMin;
	int32 rawHeight = (int32)config.yMax - (int32)config.yMin;
	fScaledMaxX = kTargetWidth;
	fScaledMaxY = rawWidth > 0
		? (uint32)((int64)rawHeight * kTargetWidth / rawWidth) : 2800;

	memset(&fSpecs, 0, sizeof(fSpecs));
	fSpecs.areaEndX = fScaledMaxX;
	fSpecs.areaEndY = fScaledMaxY;
	fSpecs.edgeMotionWidth = max_c(fScaledMaxX * 55 / 4000, (uint32)1);
	fSpecs.realMaxPressure = 50;
	fSpecs.maxPressure = 255;

	memset(fPacket, 0, sizeof(fPacket));
	memset(fWorkPacket, 0, sizeof(fWorkPacket));
	memset(fFrame, 0, sizeof(fFrame));
	memset(fContacts, 0, sizeof(fContacts));
	memset(fLastContacts, 0, sizeof(fLastContacts));
	memset(&fLastMovement, 0, sizeof(fLastMovement));
	memset(&fQueuedMovement, 0, sizeof(fQueuedMovement));
	fLastMovement.fingerWidth = 4;
	_ResetContact();

	TRACE_ALWAYS("apple touchpad: type %d, ep 0x%02x, scaled %" B_PRIu32 "x%"
		B_PRIu32 "\n", (int)config.type + 2,
		kWellspringFormats[config.type].endpoint, fScaledMaxX, fScaledMaxY);
}


AppleTouchpadProtocolHandler::~AppleTouchpadProtocolHandler()
{
	mutex_destroy(&fLock);
}


/*static*/ size_t
AppleTouchpadProtocolHandler::PacketSize(const wellspring_config& config)
{
	return kWellspringFormats[config.type].packetSize;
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

		if (fTap.pendingRelease) {
			fTap.pendingRelease = false;
			memset(movement, 0, sizeof(*movement));
			movement->fingerWidth = 4;
			fLastMovement = *movement;
			return B_OK;
		}

		if (fHasQueuedMovement) {
			fHasQueuedMovement = false;
			*movement = fQueuedMovement;
			fLastMovement = *movement;
			return B_OK;
		}

		now = system_time();
		bigtime_t wait = deadline == B_INFINITE_TIMEOUT
			? B_INFINITE_TIMEOUT : max_c(deadline - now, (bigtime_t)0);
		bool contactsDown = fLastFingerMask != 0;
		bigtime_t staleTime = fLastReportTime + kStaleContactTimeout;
		bool mayGoStale = contactsDown
			&& (wait == B_INFINITE_TIMEOUT || now + wait >= staleTime);
		if (mayGoStale)
			wait = max_c(staleTime - now, (bigtime_t)0);

		size_t packetLength = 0;
		status_t packetStatus = B_ERROR;
		bool gotPacket = false;

		{
			ConditionVariableEntry entry;
			fPacketReady.Add(&entry);

			{
				InterruptsSpinLocker locker(fPacketLock);
				fHasPacket = false;
			}

			status_t status = Device()->MaybeScheduleTransfer(NULL);
			if (status != B_OK) {
				if (status == B_DEV_NOT_READY || status == ENODEV)
					return B_DEV_NOT_READY;
				snooze(10000);
				continue;
			}

			status = entry.Wait(B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT, wait);
			if (status == B_TIMED_OUT || status == B_WOULD_BLOCK) {
				if (!mayGoStale)
					return B_TIMED_OUT;
				fFrameCount = 0;
				fFrameButtons = 0;
			} else if (status == B_INTERRUPTED) {
				return status;
			} else if (status != B_OK) {
				snooze(10000);
				continue;
			} else {
				InterruptsSpinLocker locker(fPacketLock);
				packetStatus = fPacketStatus;
				packetLength = fPacketLength;
				if (fHasPacket && packetStatus == B_OK && packetLength > 0) {
					memcpy(fWorkPacket, fPacket, packetLength);
					gotPacket = true;
				}
			}
		}

		if (gotPacket) {
			fLastReportTime = system_time();
			if (!_ParsePacket(fWorkPacket, packetLength))
				continue;
		} else if (mayGoStale && fLastFingerMask != 0) {
			// Stale timeout expired with contacts down: release them
			fFrameCount = 0;
			fFrameButtons = 0;
		} else {
			if (packetStatus == B_CANCELED)
				continue;
			snooze(10000);
			continue;
		}

		int count = _AssignSlots();
		memset(movement, 0, sizeof(*movement));
		movement->buttons = fFrameButtons;
		_TrackPosition(movement, count);
		if (!_EmulateButtons(movement, count))
			continue;

		if (fReanchor) {
			fReanchor = false;
			if (movement->buttons != 0 && !fTap.pendingRelease) {
				fQueuedMovement = *movement;
				fHasQueuedMovement = true;
				uint8 buttons = movement->buttons;
				memset(movement, 0, sizeof(*movement));
				movement->buttons = buttons;
				movement->fingerWidth = 4;
				fLastMovement = *movement;
				return B_OK;
			}
		}

		if (!fTap.pendingRelease
			&& memcmp(movement, &fLastMovement, sizeof(*movement)) == 0) {
			continue;
		}

		bool stateChanged = fTap.pendingRelease
			|| movement->buttons != fLastMovement.buttons
			|| movement->fingerWidth != fLastMovement.fingerWidth
			|| (movement->fingers == 0) != (fLastMovement.fingers == 0);
		bigtime_t emitNow = system_time();
		if (!stateChanged && emitNow - fLastEmitTime < kMinMotionInterval)
			continue;

		fLastEmitTime = emitNow;
		fLastMovement = *movement;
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
	fFrameButtons = (data[format.buttonOffset] != 0) ? BUTTON_LEFT : 0;

	size_t rawCount = (length - format.headerSize) / format.fingerSize;
	int32 rawWidth = (int32)fConfig.xMax - (int32)fConfig.xMin;
	int32 rawHeight = (int32)fConfig.yMax - (int32)fConfig.yMin;
	if (rawWidth <= 0 || rawHeight <= 0)
		return false;

	const uint8* base = data + format.headerSize + format.fingerDelta;
	for (size_t i = 0; i < rawCount; i++) {
		if (fFrameCount >= APPLE_TP_MAX_CONTACTS)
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

		// Wellspring raw Y already increases upwards, matching movement_maker.
		contact& c = fFrame[fFrameCount++];
		c.x = (uint32)((int64)rawX * fScaledMaxX / rawWidth);
		c.y = (uint32)((int64)rawY * fScaledMaxY / rawHeight);
	}

	return true;
}


/*!	Assigns contacts of the current frame to persistent slots using greedy
	nearest-neighbor matching against the previous frame's active slots.
*/
int
AppleTouchpadProtocolHandler::_AssignSlots()
{
	contact contacts[APPLE_TP_MAX_CONTACTS];
	uint32 mask = 0;
	bool placed[APPLE_TP_MAX_CONTACTS];
	bool slotUsed[APPLE_TP_MAX_CONTACTS];
	memset(placed, 0, sizeof(placed));
	memset(slotUsed, 0, sizeof(slotUsed));

	// Match existing active slots to the nearest incoming contact
	for (uint32 match = 0; match < fFrameCount; match++) {
		int bestSlot = -1;
		int bestIdx = -1;
		int64 bestDist = INT64_MAX;

		for (int slot = 0; slot < APPLE_TP_MAX_CONTACTS; slot++) {
			if ((fLastFingerMask & (1u << slot)) == 0 || slotUsed[slot])
				continue;

			for (uint32 i = 0; i < fFrameCount; i++) {
				if (placed[i])
					continue;
				int64 dx = (int64)fFrame[i].x - (int64)fLastContacts[slot].x;
				int64 dy = (int64)fFrame[i].y - (int64)fLastContacts[slot].y;
				int64 dist = dx * dx + dy * dy;
				if (dist < bestDist) {
					bestDist = dist;
					bestSlot = slot;
					bestIdx = (int)i;
				}
			}
		}

		if (bestSlot < 0 || bestIdx < 0)
			break;

		contacts[bestSlot] = fFrame[bestIdx];
		mask |= 1u << bestSlot;
		slotUsed[bestSlot] = true;
		placed[bestIdx] = true;
	}

	// Place remaining new contacts into free slots (prefer slots unused last frame)
	for (uint32 i = 0; i < fFrameCount; i++) {
		if (placed[i])
			continue;
		int freeSlot = -1;
		for (int slot = 0; slot < APPLE_TP_MAX_CONTACTS; slot++) {
			if ((mask & (1u << slot)) != 0)
				continue;
			if ((fLastFingerMask & (1u << slot)) == 0) {
				freeSlot = slot;
				break;
			}
			if (freeSlot < 0)
				freeSlot = slot;
		}
		if (freeSlot < 0)
			break;

		contacts[freeSlot] = fFrame[i];
		mask |= 1u << freeSlot;
	}

	fFingerMask = mask;
	int count = 0;
	for (int slot = 0; slot < APPLE_TP_MAX_CONTACTS; slot++) {
		if ((mask & (1u << slot)) != 0) {
			fContacts[slot] = contacts[slot];
			count++;
		}
	}

	fFrameCount = 0;
	return count;
}


void
AppleTouchpadProtocolHandler::_TrackPosition(touchpad_movement* movement,
	int count)
{
	uint32 common = fFingerMask & fLastFingerMask;
	uint32 sumX = 0, sumY = 0;
	int32 deltaX = 0, deltaY = 0, moved = -1;
	int32 moves[APPLE_TP_MAX_CONTACTS];
	memset(moves, 0, sizeof(moves));
	int followed = -1;

	for (int i = 0; i < APPLE_TP_MAX_CONTACTS; i++) {
		if ((fFingerMask & (1u << i)) == 0)
			continue;
		sumX += fContacts[i].x;
		sumY += fContacts[i].y;

		if ((common & (1u << i)) == 0)
			continue;
		int32 dx = (int32)fContacts[i].x - (int32)fLastContacts[i].x;
		int32 dy = (int32)fContacts[i].y - (int32)fLastContacts[i].y;
		moves[i] = abs(dx) + abs(dy);
		if (moves[i] > moved) {
			moved = moves[i];
			deltaX = dx;
			deltaY = dy;
			followed = i;
		}
	}

	if (movement->buttons != 0 && count > 0) {
		int anchor = fAnchor;
		if (anchor < 0 || (fFingerMask & (1u << anchor)) == 0) {
			anchor = followed;
			for (int i = 0; anchor < 0 && i < APPLE_TP_MAX_CONTACTS; i++) {
				if ((fFingerMask & (1u << i)) != 0)
					anchor = i;
			}
		} else if (followed >= 0 && followed != anchor
			&& moves[followed] >= moves[anchor] + kAnchorSwitchMovement) {
			anchor = followed;
		}
		int32 x = (int32)fContacts[anchor].x;
		int32 y = (int32)fContacts[anchor].y;
		if (anchor != fAnchor && fLastFingerMask != 0
			&& abs(x - fPositionX) + abs(y - fPositionY) > 2) {
			fReanchor = true;
		}
		fAnchor = anchor;
		fPositionX = x;
		fPositionY = y;
	} else if (count > 0 && fLastFingerMask == 0) {
		fAnchor = -1;
		fPositionX = (int32)(sumX / (uint32)count);
		fPositionY = (int32)(sumY / (uint32)count);
	} else {
		fAnchor = -1;
		fPositionX += deltaX;
		fPositionY += deltaY;

		if (followed >= 0 && count == 1) {
			fPositionX += pull_towards((int32)fContacts[followed].x
				- fPositionX, deltaX);
			fPositionY += pull_towards((int32)fContacts[followed].y
				- fPositionY, deltaY);
		}

		fPositionX = min_c(max_c(fPositionX, (int32)0), (int32)fScaledMaxX);
		fPositionY = min_c(max_c(fPositionY, (int32)0), (int32)fScaledMaxY);
	}

	memcpy(fLastContacts, fContacts, sizeof(fLastContacts));
	fLastFingerMask = fFingerMask;

	movement->fingers = fFingerMask;
	if (count == 0) {
		movement->fingerWidth = 4;
		return;
	}

	movement->xPosition = (uint32)max_c(fPositionX, (int32)1);
	movement->yPosition = (uint32)fPositionY;
	movement->zPressure = kContactPressure;
	if (count == 1)
		movement->fingerWidth = 5;
	else
		movement->fingerWidth = count == 2 ? 0 : 1;
}


int
AppleTouchpadProtocolHandler::_ClickFingers(int count,
	const contact** presser) const
{
	const contact* lowest = NULL;
	int low = 0;
	for (int i = 0; i < APPLE_TP_MAX_CONTACTS; i++) {
		if ((fFingerMask & (1u << i)) == 0)
			continue;
		if (lowest == NULL || fContacts[i].y < lowest->y)
			lowest = &fContacts[i];
		if (fContacts[i].y < fScaledMaxY / 5)
			low++;
	}

	*presser = lowest;
	if (count == 2 && low == 1)
		return 1;
	return count;
}


bool
AppleTouchpadProtocolHandler::_EmulateButtons(touchpad_movement* movement,
	int count)
{
	bigtime_t now = system_time();

	if (fTap.ignore) {
		if (count == 0)
			_ResetContact();
		return false;
	}

	if (count > 0 && fTap.lastCount == 0) {
		fTap.startTime = now;
		fTap.maxFingers = 0;
		fTap.moved = false;
		fTap.clicked = false;
	}
	fTap.lastCount = count;

	if (count >= 2) {
		uint32 slop = max_c(fScaledMaxX / 30, (uint32)1);
		if (fTap.maxFingers < 2) {
			fTap.tapX = movement->xPosition;
			fTap.tapY = movement->yPosition;
		} else if (abs((int32)movement->xPosition - (int32)fTap.tapX)
				> (int32)slop
			|| abs((int32)movement->yPosition - (int32)fTap.tapY)
				> (int32)slop) {
			fTap.moved = true;
		}
	}
	fTap.maxFingers = max_c(fTap.maxFingers, count);

	if (movement->buttons != 0)
		fTap.clicked = true;

	if ((movement->buttons & BUTTON_LEFT) != 0) {
		if (fTap.clickButton == 0) {
			const contact* presser = NULL;
			int fingers = _ClickFingers(count, &presser);
			if (fingers >= 3)
				fTap.clickButton = BUTTON_MIDDLE;
			else if (fingers == 2)
				fTap.clickButton = BUTTON_RIGHT;
			else if (fingers == 1 && presser != NULL
				&& presser->y < fScaledMaxY / 5
				&& presser->x > fScaledMaxX / 2) {
				fTap.clickButton = BUTTON_RIGHT;
			} else
				fTap.clickButton = BUTTON_LEFT;
		}
		movement->buttons
			= (movement->buttons & ~BUTTON_LEFT) | fTap.clickButton;
	} else {
		fTap.clickButton = 0;
	}

	if (fTap.clicked && count >= 2) {
		movement->fingers &= -movement->fingers;
		movement->fingerWidth = 5;
	}
	if (fTap.maxFingers >= 2 && count < 2 && !fTap.moved
		&& !fTap.clicked && now - fTap.startTime < kMultiFingerTapTimeout) {
		uint32 button = fTap.maxFingers == 2 ? BUTTON_RIGHT : BUTTON_MIDDLE;
		_ResetContact();
		fTap.ignore = count > 0;
		fTap.lastCount = count;
		memset(movement, 0, sizeof(*movement));
		movement->buttons = button;
		movement->fingerWidth = 4;
		fTap.pendingRelease = true;
	}
	return true;
}

void
AppleTouchpadProtocolHandler::_ResetContact()
{
	memset(&fTap, 0, sizeof(fTap));
}
