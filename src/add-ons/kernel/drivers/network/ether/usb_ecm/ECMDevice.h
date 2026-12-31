/*
	Driver for USB Ethernet Control Model devices
	Copyright (C) 2008 Michael Lotz <mmlr@mlotz.ch>
	Distributed under the terms of the MIT license.
*/
#ifndef _USB_ECM_DEVICE_H_
#define _USB_ECM_DEVICE_H_

#include <lock.h>

#include "Driver.h"

class ECMDevice {
public:
							ECMDevice(usb_device device);
							~ECMDevice();

		status_t			InitCheck() { return fStatus; };
		bool				WaitForCallbacks();

		status_t			Open();
		bool				IsOpen() { return fOpen; };

		status_t			Close();
		status_t			Free();

		status_t			Read(uint8 *buffer, size_t *numBytes);
		status_t			Write(const uint8 *buffer, size_t *numBytes);
		status_t			Control(uint32 op, void *buffer, size_t length);

		void				Removed();
		bool				IsRemoved() { return fRemoved; };

		status_t			CompareAndReattach(usb_device device);

private:
static	void				_ReadCallback(void *cookie, int32 status,
								void *data, size_t actualLength);
static	void				_WriteCallback(void *cookie, int32 status,
								void *data, size_t actualLength);
static	void				_NotifyCallback(void *cookie, int32 status,
								void *data, size_t actualLength);

		status_t			_Open();
		status_t			_SetupDevice();
		void				_CheckNotifications();
		status_t			_AllocateBuffers();
		bool				_IsOnXHCI();
		void				_EnableTransfers(bool enable);
		status_t			_QueueReads();
		void				_SetAlternate(uint8 interface, uint8 alternate);
		void				_EnableMulticast();
		status_t			_ReadMACAddress(usb_device device, uint8 *buffer);

		// state tracking
		status_t			fStatus;
		bool				fOpen;
		bool				fRemoved;
		int32				fInsideNotify;
		int32				fNotifyQueued;
		int32				fOpening;
		usb_device			fDevice;
		uint16				fVendorID;
		uint16				fProductID;

		// interface and device infos
		uint8				fControlInterfaceIndex;
		uint8				fDataInterfaceIndex;
		uint8				fMACAddressIndex;
		uint16				fMaxSegmentSize;

		// pipes for notifications and data io
		usb_pipe			fNotifyEndpoint;
		usb_pipe			fReadEndpoint;
		usb_pipe			fWriteEndpoint;

		// Each frame is a transfer of its own. Several are kept queued in each
		// direction, or the bus is idle until the stack has taken a frame and
		// asks for the next one. The xhci driver takes no more than 15 per
		// endpoint. The drivers for the older controllers don't keep several
		// bulk transfers of an endpoint in order, so they get one at a time.
		enum {
			kMaxQueuedTransfers = 15
		};
		struct read_slot {
			ECMDevice *		device;
			uint8 *			buffer;
			size_t			length;
			int32			status;
				// B_BUSY until the transfer is done
			bool			stale;
				// queued before the device was closed or removed
			bool			retry;
				// the only one queued, after an error
		};
		int32				fQueueLength;
		uint16				fWriteMaxPacketSize;
		size_t				fBufferSize;
		bool				fTransfersEnabled;
			// changed with both locks held

		mutex				fReadLock;
		read_slot			fReadSlots[kMaxQueuedTransfers];
		sem_id				fReadDoneSem;
			// counts the completed reads
		int32				fReadHead;
		int32				fReadsQueued;
			// including the completed ones nobody has taken yet
		bool				fReadRetry;
			// queue a single read until one has succeeded

		mutex				fWriteLock;
		uint8 *				fWriteBuffers[kMaxQueuedTransfers];
		sem_id				fWriteFreeSem;
			// counts the free buffers
		int32				fWriteNext;
		enum {
			kWriteReady = 0,
			kWriteFailed,
				// the halt has to be cleared
			kWriteRetrying
				// a single write is queued, no other until it has succeeded
		};
		int32				fWriteState;

		uint8 *				fNotifyBuffer;
		uint32				fNotifyBufferLength;

		// connection data
		sem_id				fLinkStateChangeSem;
		uint8				fMACAddress[6];
		bool				fHasConnection;
		bool				fConnectionNotified;
			// the device reports its link with NetworkConnection
		bool				fLinkReported;
			// with either notification
		bigtime_t			fOpenTime;
		uint32				fDownstreamSpeed;
		uint32				fUpstreamSpeed;
		bool				fReceiveMulticast;
};

#endif //_USB_ECM_DEVICE_H_
