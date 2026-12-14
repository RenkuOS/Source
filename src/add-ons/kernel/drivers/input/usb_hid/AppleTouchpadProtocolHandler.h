/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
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


#define APPLE_TP_MAX_CONTACTS		5
#define APPLE_TP_MAX_PACKET_SIZE	544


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
									const wellspring_config& config);
	virtual						~AppleTouchpadProtocolHandler();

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
			struct contact {
				uint32			x;
				uint32			y;
			};

			status_t			_ReadMovement(touchpad_movement* movement,
									bigtime_t timeout, uint32* cookie);
			bool				_ParsePacket(const uint8* data, size_t length);
			int					_AssignSlots();
			void				_TrackPosition(touchpad_movement* movement,
									int count);
			int					_ClickFingers(int count,
									const contact** presser) const;
			bool				_EmulateButtons(touchpad_movement* movement,
									int count);
			void				_ResetContact();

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
			contact				fFrame[APPLE_TP_MAX_CONTACTS];
			uint32				fFrameCount;
			uint32				fFrameButtons;

			// Persistent contact slots tracked across frames
			contact				fContacts[APPLE_TP_MAX_CONTACTS];
			uint32				fFingerMask;
			contact				fLastContacts[APPLE_TP_MAX_CONTACTS];
			uint32				fLastFingerMask;
			int32				fPositionX;
			int32				fPositionY;
			bigtime_t			fLastReportTime;
			bigtime_t			fLastEmitTime;
			touchpad_movement	fLastMovement;
			int					fAnchor;
			bool				fReanchor;
			touchpad_movement	fQueuedMovement;
			bool				fHasQueuedMovement;

			// Clickpad button & multi-finger tap emulation state
			struct tap_state {
				uint32			clickButton;
				int				lastCount;
				int				maxFingers;
				bigtime_t		startTime;
				uint32			tapX;
				uint32			tapY;
				bool			moved;
				bool			clicked;
				bool			ignore;
				bool			pendingRelease;
			} fTap;
};


#endif	// APPLE_TOUCHPAD_PROTOCOL_HANDLER_H
