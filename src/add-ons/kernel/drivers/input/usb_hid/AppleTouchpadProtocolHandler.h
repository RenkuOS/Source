/*
 * Copyright 2026, Lionel Touati. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef APPLE_TOUCHPAD_PROTOCOL_HANDLER_H
#define APPLE_TOUCHPAD_PROTOCOL_HANDLER_H


#include <USB3.h>
#include <condition_variable.h>
#include <keyboard_mouse_driver.h>
#include <lock.h>

#include "ProtocolHandler.h"
#include "TouchpadContactTracker.h"


#define APPLE_TP_MAX_PACKET_SIZE	544
#define APPLE_TP_MAX_RAW_FINGERS	16


struct apple_raw_contact {
	int32	x;
	int32	y;
	bool	isEdgePalm;
};


struct wellspring_config;


/*!	Handles Apple USB BCM5974 / Wellspring multitouch trackpads (MacBook /
	MacBook Air / MacBook Pro). Switches the raw multitouch interface into
	Wellspring mode and translates finger packets into Haiku's MS_IS_TOUCHPAD /
	MS_READ_TOUCHPAD protocol so native two-finger scrolling, tapping, right-
	and middle-clicking, and Preferences -> Input -> Touchpad work directly.
*/
class AppleTouchpadProtocolHandler : public ProtocolHandler {
public:
								AppleTouchpadProtocolHandler(HIDDevice* device,
									usb_device usbDevice,
									const wellspring_config& config);
	virtual						~AppleTouchpadProtocolHandler();

	static	bool				MatchesDevice(uint16 vendorID,
									uint16 productID);
	static	const wellspring_config* Match(uint16 vendorID, uint16 productID,
									uint8 endpointAddress);
	static	size_t				PacketSize(const wellspring_config& config);
	static	status_t			SetMultitouchMode(usb_device device,
									const wellspring_config& config,
									bool enable);

			void				HandlePacket(status_t status,
									const uint8* data, size_t length);

	virtual	status_t			Control(uint32* cookie, uint32 op,
									void* buffer, size_t length);

private:
			bool				_ConsumePendingPacket(status_t& packetStatus,
									size_t& packetLength, bool& gotPacket);
			status_t			_ReadMovement(touchpad_movement* movement,
									bigtime_t timeout, uint32* cookie);
			bool				_ParsePacket(const uint8* data, size_t length);

			usb_device			fUsbDevice;
			const wellspring_config& fConfig;
			uint32				fScaledMaxX;
			uint32				fScaledMaxY;
			touchpad_specs		fSpecs;

			mutex				fLock;
			spinlock			fPacketLock;
			ConditionVariable	fPacketReady;
			uint8				fPacket[APPLE_TP_MAX_PACKET_SIZE];
			uint8				fWorkPacket[APPLE_TP_MAX_PACKET_SIZE];
			size_t				fPacketLength;
			status_t			fPacketStatus;
			bool				fHasPacket;

			// Contacts extracted from the latest packet before slot matching
			touchpad_contact	fFrame[HID_TOUCHPAD_MAX_CONTACTS];
			uint32				fFrameCount;
			uint32				fFrameButtons;

			// Per-contact edge-palm classification latched when each contact
			// lands so pressing hard near the edge mid-gesture never flickers.
			apple_raw_contact	fRawContacts[APPLE_TP_MAX_RAW_FINGERS];
			uint32				fRawContactCount;

			TouchpadContactTracker fTracker;
			bigtime_t			fStaleWaitElapsed;
			bigtime_t			fLastEmitTime;
};


#endif	// APPLE_TOUCHPAD_PROTOCOL_HANDLER_H
