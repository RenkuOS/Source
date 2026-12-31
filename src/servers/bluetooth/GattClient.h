/*
 * Copyright 2026, Felipe De Bene
 * SPDX-License-Identifier: MIT
 */
#ifndef _GATT_CLIENT_H_
#define _GATT_CLIENT_H_


#include <DataIO.h>
#include <ObjectList.h>
#include <OS.h>

#include <bluetooth/bluetooth.h>


/* The ATT protocol errors callers act on (Core 4.0 Vol 3 Part F 3.4.1.1) */
enum {
	kAttErrorInsufficientAuthentication	= 0x05,
	kAttErrorInvalidOffset				= 0x07,
	kAttErrorAttributeNotFound			= 0x0a,
	kAttErrorAttributeNotLong			= 0x0b,
	kAttErrorInsufficientEncryption		= 0x0f
};


struct GattService {
	uint16	startHandle;
	uint16	endHandle;
	uint16	uuid16;
		// 0 for a 128-bit UUID outside the Bluetooth base
};

struct GattCharacteristic {
	uint16	declarationHandle;
	uint16	valueHandle;
	uint8	properties;
	uint16	uuid16;
		// 0 for a 128-bit UUID outside the Bluetooth base
};

struct GattDescriptor {
	uint16	handle;
	uint16	uuid16;
		// 0 for a 128-bit UUID outside the Bluetooth base
};


typedef void (*gatt_notification_hook)(void* cookie, const uint8* value,
	size_t length);


/*!	A minimal ATT/GATT client (Core 4.0 Vol 3 Parts F and G) over the LE
	fixed channel 4 (ATT), enough to discover and drive a HID service.

	One request is outstanding at a time, and everything runs on the thread
	of the caller: give it a worker thread of its own, never the server
	event thread. A request that gets no answer within 30 seconds kills the
	ATT bearer (Part F 3.3.3): every call after that fails, only
	Disconnect() is left.

	Notifications arrive interleaved with responses and are handed to the
	hook registered for their attribute handle, on this same thread,
	whether they come during a request or during ServeNotifications().
*/
class GattClient {
public:
								GattClient(const bdaddr_t& peer);
								~GattClient();

			status_t			Connect();
			void				Disconnect();

			void				SetAbortFlag(int32* flag)
									{ fAbortFlag = flag; }
									// polled (atomically) in the receive
									// loops: once nonzero, everything fails
									// with B_CANCELED, promptly - the way
									// the owner of the flag takes a worker
									// thread off this client

			uint16				Mtu() const { return fMtu; }
			uint8				LastAttError() const { return fLastAttError; }

			status_t			ExchangeMtu();
			status_t			DiscoverPrimaryServices(uint16 uuid16,
									BObjectList<GattService, true>& services);
			status_t			DiscoverCharacteristics(uint16 startHandle,
									uint16 endHandle,
									BObjectList<GattCharacteristic, true>&
										characteristics);
			status_t			FindDescriptors(uint16 startHandle,
									uint16 endHandle,
									BObjectList<GattDescriptor, true>&
										descriptors);
			status_t			ReadValue(uint16 handle, BMallocIO& value);
			status_t			WriteValue(uint16 handle, const uint8* value,
									size_t length, bool withResponse);
			status_t			RegisterNotification(uint16 valueHandle,
									gatt_notification_hook hook, void* cookie);
			status_t			ServeNotifications();

private:
			struct Registration;

			status_t			_Discover(uint8 opcode, uint16 startHandle,
									uint16 endHandle, uint16 uuid16,
									void* list);
			status_t			_Transaction(const uint8* request,
									size_t requestLength, uint8* response,
									size_t* responseLength);
			status_t			_ReadPdu(uint8* buffer, size_t* length,
									bigtime_t deadline);
			void				_DispatchNotification(const uint8* pdu,
									size_t length);

private:
			bdaddr_t			fPeer;
			int					fSocket;
			uint16				fMtu;
			bool				fDead;
			uint8				fLastAttError;
			int32*				fAbortFlag;
			BObjectList<Registration, true> fRegistrations;
};


#endif	// _GATT_CLIENT_H_
