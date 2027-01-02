/*
 * Copyright 2026, RenkuOS Contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef APPLE_SPI_TOUCHPAD_H
#define APPLE_SPI_TOUCHPAD_H


#include <keyboard_mouse_driver.h>
#include <lock.h>

#include "AppleSPIProtocol.h"
#include "TouchpadContactTracker.h"


#define APPLE_SPI_TP_QUEUE		64


//!	The trackpad, published as a touchpad: input_server's touchpad code
//	(movement_maker) does pointer motion, tapping and scrolling from the
//	positions reported here. The tracker shared with the USB and I2C HID
//	touchpads follows the fingers and handles the button under the pad.
class AppleSPITouchpad {
public:
								AppleSPITouchpad();
								~AppleSPITouchpad();

			status_t			InitCheck() const { return fStatus; }

			bool				IsOpen() const { return fOpenCount > 0; }
			status_t			Open(uint32 flags);
			status_t			Close();

			void				Removed();

			void				SetPublishPath(char* publishPath);

			status_t			Control(uint32 op, void* buffer, size_t length);

			// from the transport
			void				SetModel(uint8 model);
			bool				HandleReport(const uint8* payload,
									size_t length);
			void				ReleaseContacts();

private:
			int					_ParseReport(const uint8* payload,
									size_t length, touchpad_contact* contacts);
			void				_ProcessContacts(
									const touchpad_contact* contacts, int count,
									uint32 buttons);

			void				_Queue(const touchpad_movement& movement);
			status_t			_Dequeue(touchpad_movement* movement,
									bigtime_t timeout);

private:
			status_t			fStatus;
			int32				fOpenCount;
			bool				fRemoved;
			char*				fPublishPath;

			// below belongs to the reader thread
			int32				fMinX;			// device units
			int32				fMinY;
			int32				fDeviceWidth;
			int32				fMaxX;			// as reported
			int32				fMaxY;
			TouchpadContactTracker fTracker;
			int32				fLoggedProblems;	// first few, for debugging

			// guards all below
			mutex				fLock;
			touchpad_specs		fSpecs;

			// events for MS_READ_TOUCHPAD
			sem_id				fQueueSem;
			touchpad_movement	fQueue[APPLE_SPI_TP_QUEUE];
			uint32				fQueueHead;
			uint32				fQueueCount;
			uint32				fCloseCount;	// times all were closed
};


#endif // APPLE_SPI_TOUCHPAD_H
