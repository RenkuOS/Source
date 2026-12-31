/*
 * Copyright 2026, Felipe De Bene
 * SPDX-License-Identifier: MIT
 */


#include "GattClient.h"

#include <errno.h>
#include <new>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <OS.h>

#include <bluetooth/L2CAP/btL2CAP.h>

#include "Debug.h"


// The ATT opcodes this client speaks (Core 4.0 Vol 3 Part F 3.4.8). Every
// request it sends has the response opcode one above its own.
enum {
	kAttErrorResponse			= 0x01,
	kAttExchangeMtuRequest		= 0x02,
	kAttFindInformationRequest	= 0x04,
	kAttReadByTypeRequest		= 0x08,
	kAttReadRequest				= 0x0a,
	kAttReadBlobRequest			= 0x0c,
	kAttReadByGroupTypeRequest	= 0x10,
	kAttWriteRequest			= 0x12,
	kAttNotification			= 0x1b,
	kAttWriteCommand			= 0x52
};

static const uint16 kGattPrimaryService = 0x2800;
static const uint16 kGattCharacteristic = 0x2803;

static const uint16 kAttCid = 0x0004;
static const uint16 kAttDefaultMtu = 23;
static const uint16 kAttRequestedMtu = 185;
static const size_t kMaxPdu = 512;
static const size_t kMaxLongValue = 8192;
static const bigtime_t kAttTransactionTimeout = 30 * 1000000LL;
	// Part F 3.3.3: a transaction times out after 30 seconds, and the
	// bearer must not be used afterwards
static const bigtime_t kAbortPollInterval = 250000;
	// how long a receive blocks before the abort flag is looked at again


struct GattClient::Registration {
	uint16					handle;
	gatt_notification_hook	hook;
	void*					cookie;
};


static inline uint16
read_le16(const uint8* buffer)
{
	return (uint16)(buffer[0] | (buffer[1] << 8));
}


static inline void
write_le16(uint8* buffer, uint16 value)
{
	buffer[0] = (uint8)(value & 0xff);
	buffer[1] = (uint8)(value >> 8);
}


/*!	The 16-bit UUID of a 128-bit one on the Bluetooth base
	(0000xxxx-0000-1000-8000-00805F9B34FB), 0 for any other. ATT carries
	128-bit UUIDs in little endian.
*/
static uint16
uuid16_from_le128(const uint8* uuid)
{
	static const uint8 kBase[12] = {
		0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80,
		0x00, 0x10, 0x00, 0x00
	};
	if (memcmp(uuid, kBase, sizeof(kBase)) != 0 || uuid[14] != 0
		|| uuid[15] != 0) {
		return 0;
	}
	return read_le16(uuid + 12);
}


//	#pragma mark - GattClient


GattClient::GattClient(const bdaddr_t& peer)
	:
	fPeer(peer),
	fSocket(-1),
	fMtu(kAttDefaultMtu),
	fDead(false),
	fLastAttError(0),
	fAbortFlag(NULL),
	fRegistrations(8)
{
}


GattClient::~GattClient()
{
	Disconnect();
}


status_t
GattClient::Connect()
{
	if (fSocket >= 0)
		return B_OK;

	fSocket = socket(PF_BLUETOOTH, SOCK_STREAM, BLUETOOTH_PROTO_L2CAP);
	if (fSocket < 0)
		return errno;

	// the ATT fixed channel of the existing LE link; connect() fails with
	// ENOTCONN when there is none
	sockaddr_l2cap address = {};
	address.l2cap_len = sizeof(address);
	address.l2cap_family = AF_BLUETOOTH;
	address.l2cap_psm = 0;
	address.l2cap_cid = kAttCid;
	address.l2cap_bdaddr = fPeer;

	if (connect(fSocket, (sockaddr*)&address, sizeof(address)) < 0) {
		status_t status = errno;
		TRACE_BT("GATT: cannot connect the ATT channel: %s\n",
			strerror(status));
		Disconnect();
		return status;
	}

	fMtu = kAttDefaultMtu;
	fDead = false;
	return B_OK;
}


void
GattClient::Disconnect()
{
	if (fSocket >= 0) {
		close(fSocket);
		fSocket = -1;
	}
	fDead = true;
}


status_t
GattClient::ExchangeMtu()
{
	uint8 request[3] = { kAttExchangeMtuRequest };
	write_le16(request + 1, kAttRequestedMtu);

	uint8 response[kMaxPdu];
	size_t length = sizeof(response);
	status_t status = _Transaction(request, sizeof(request), response,
		&length);
	if (status == B_NOT_SUPPORTED) {
		// a server without Exchange MTU; both sides keep the default
		return B_OK;
	}
	if (status != B_OK)
		return status;
	if (length < 3)
		return B_BAD_DATA;

	uint16 serverMtu = read_le16(response + 1);
	if (serverMtu < kAttDefaultMtu)
		serverMtu = kAttDefaultMtu;
	fMtu = min_c(kAttRequestedMtu, serverMtu);
	TRACE_BT("GATT: MTU %u\n", (unsigned)fMtu);
	return B_OK;
}


status_t
GattClient::DiscoverPrimaryServices(uint16 uuid16,
	BObjectList<GattService, true>& services)
{
	return _Discover(kAttReadByGroupTypeRequest, 0x0001, 0xffff, uuid16,
		&services);
}


status_t
GattClient::DiscoverCharacteristics(uint16 startHandle, uint16 endHandle,
	BObjectList<GattCharacteristic, true>& characteristics)
{
	return _Discover(kAttReadByTypeRequest, startHandle, endHandle, 0,
		&characteristics);
}


status_t
GattClient::FindDescriptors(uint16 startHandle, uint16 endHandle,
	BObjectList<GattDescriptor, true>& descriptors)
{
	return _Discover(kAttFindInformationRequest, startHandle, endHandle, 0,
		&descriptors);
}


/*!	Reads the whole value: what does not fit the first Read Response (a
	Report Map routinely does not) is fetched with Read Blob Requests.
*/
status_t
GattClient::ReadValue(uint16 handle, BMallocIO& value)
{
	value.SetSize(0);
	value.Seek(0, SEEK_SET);

	uint8 request[5] = { kAttReadRequest };
	write_le16(request + 1, handle);

	uint8 response[kMaxPdu];
	size_t length = sizeof(response);
	status_t status = _Transaction(request, 3, response, &length);
	if (status != B_OK)
		return status;

	status = value.WriteExactly(response + 1, length - 1);
	if (status != B_OK)
		return status;

	// a value of exactly MTU - 1 bytes may go on
	while (length == fMtu && value.BufferLength() < kMaxLongValue) {
		request[0] = kAttReadBlobRequest;
		write_le16(request + 3, (uint16)value.BufferLength());

		length = sizeof(response);
		status = _Transaction(request, 5, response, &length);
		if (status != B_OK) {
			// the value was complete after all
			if (fLastAttError == kAttErrorInvalidOffset
				|| fLastAttError == kAttErrorAttributeNotLong) {
				return B_OK;
			}
			return status;
		}
		if (length <= 1)
			return B_OK;

		status = value.WriteExactly(response + 1, length - 1);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


status_t
GattClient::WriteValue(uint16 handle, const uint8* value, size_t length,
	bool withResponse)
{
	if (length + 3 > fMtu)
		return B_BAD_VALUE;

	uint8 request[kMaxPdu];
	request[0] = withResponse ? kAttWriteRequest : kAttWriteCommand;
	write_le16(request + 1, handle);
	memcpy(request + 3, value, length);

	if (!withResponse) {
		if (fDead || fSocket < 0)
			return ENOTCONN;
		if (send(fSocket, request, length + 3, 0) < 0)
			return errno;
		return B_OK;
	}

	uint8 response[kMaxPdu];
	size_t responseLength = sizeof(response);
	return _Transaction(request, length + 3, response, &responseLength);
}


status_t
GattClient::RegisterNotification(uint16 valueHandle,
	gatt_notification_hook hook, void* cookie)
{
	Registration* registration = new(std::nothrow) Registration;
	if (registration == NULL || !fRegistrations.AddItem(registration)) {
		delete registration;
		return B_NO_MEMORY;
	}
	registration->handle = valueHandle;
	registration->hook = hook;
	registration->cookie = cookie;
	return B_OK;
}


/*!	Blocks on the socket and hands out notifications, until the connection
	goes away. The caller's thread becomes the notification pump.
*/
status_t
GattClient::ServeNotifications()
{
	while (true) {
		uint8 pdu[kMaxPdu];
		size_t length = sizeof(pdu);
		status_t status = _ReadPdu(pdu, &length, 0);
		if (status != B_OK)
			return status;

		if (pdu[0] == kAttNotification)
			_DispatchNotification(pdu, length);
		else
			TRACE_BT("GATT: unexpected PDU 0x%02x while serving\n", pdu[0]);
	}
}


//	#pragma mark - wire


/*!	The discovery walk of Part G: one request per page, from startHandle
	on, until Attribute Not Found ends the range. Services come by Read By
	Group Type, characteristics by Read By Type, descriptors by Find
	Information; each response carries entries of one size, short with
	16-bit UUIDs or long with 128-bit ones, anything else is rejected.
	uuid16 filters services, the other two keep everything; list points to
	the BObjectList of the entries of the request.
*/
status_t
GattClient::_Discover(uint8 opcode, uint16 startHandle, uint16 endHandle,
	uint16 uuid16, void* list)
{
	uint16 start = startHandle;

	while (start <= endHandle) {
		uint8 request[7] = { opcode };
		write_le16(request + 1, start);
		write_le16(request + 3, endHandle);
		size_t requestLength = 5;
		if (opcode != kAttFindInformationRequest) {
			write_le16(request + 5,
				opcode == kAttReadByGroupTypeRequest
					? kGattPrimaryService : kGattCharacteristic);
			requestLength = 7;
		}

		uint8 response[kMaxPdu];
		size_t length = sizeof(response);
		status_t status = _Transaction(request, requestLength, response,
			&length);
		if (status == B_ENTRY_NOT_FOUND)
			return B_OK;
		if (status != B_OK)
			return status;

		// [opcode][entry length or, for Find Information, format][entries]
		if (length < 2)
			return B_BAD_DATA;
		size_t entryLength = response[1];
		size_t shortEntry = 6, longEntry = 20;
		if (opcode == kAttReadByTypeRequest) {
			shortEntry = 7;
			longEntry = 21;
		} else if (opcode == kAttFindInformationRequest) {
			shortEntry = 4;
			longEntry = 18;
			entryLength = response[1] == 0x01 ? 4
				: (response[1] == 0x02 ? 18 : 0);
		}
		if ((entryLength != shortEntry && entryLength != longEntry)
			|| length < 2 + entryLength) {
			return B_BAD_DATA;
		}

		uint16 lastHandle = 0;
		for (size_t offset = 2; offset + entryLength <= length;
				offset += entryLength) {
			const uint8* entry = response + offset;
			if (read_le16(entry) < start) {
				// going backwards would walk this range forever
				return B_BAD_DATA;
			}
			bool isLong = entryLength == longEntry;

			if (opcode == kAttReadByGroupTypeRequest) {
				uint16 end = read_le16(entry + 2);
				if (end < read_le16(entry))
					return B_BAD_DATA;
				uint16 uuid = isLong ? uuid16_from_le128(entry + 4)
					: read_le16(entry + 4);
				if (uuid16 == 0 || uuid == uuid16) {
					GattService* service = new(std::nothrow) GattService;
					if (service == NULL || !((BObjectList<GattService, true>*)
							list)->AddItem(service)) {
						delete service;
						return B_NO_MEMORY;
					}
					service->startHandle = read_le16(entry);
					service->endHandle = end;
					service->uuid16 = uuid;
				}
				lastHandle = end;
			} else if (opcode == kAttReadByTypeRequest) {
				GattCharacteristic* characteristic
					= new(std::nothrow) GattCharacteristic;
				if (characteristic == NULL
					|| !((BObjectList<GattCharacteristic, true>*)
						list)->AddItem(characteristic)) {
					delete characteristic;
					return B_NO_MEMORY;
				}
				characteristic->declarationHandle = read_le16(entry);
				characteristic->properties = entry[2];
				characteristic->valueHandle = read_le16(entry + 3);
				characteristic->uuid16 = isLong
					? uuid16_from_le128(entry + 5) : read_le16(entry + 5);
				lastHandle = characteristic->declarationHandle;
			} else {
				GattDescriptor* descriptor = new(std::nothrow) GattDescriptor;
				if (descriptor == NULL
					|| !((BObjectList<GattDescriptor, true>*)
						list)->AddItem(descriptor)) {
					delete descriptor;
					return B_NO_MEMORY;
				}
				descriptor->handle = read_le16(entry);
				descriptor->uuid16 = isLong ? uuid16_from_le128(entry + 2)
					: read_le16(entry + 2);
				lastHandle = descriptor->handle;
			}
		}

		if (lastHandle >= endHandle)
			return B_OK;
		start = lastHandle + 1;
	}
	return B_OK;
}


/*!	Sends the request and waits for its response, dispatching the
	notifications that come in between. ATT has one transaction in flight
	at a time; a timeout kills the bearer for good (Part F 3.3.3).
*/
status_t
GattClient::_Transaction(const uint8* request, size_t requestLength,
	uint8* response, size_t* responseLength)
{
	if (fDead || fSocket < 0)
		return ENOTCONN;

	fLastAttError = 0;
	ssize_t written = send(fSocket, request, requestLength, 0);
	if (written < 0)
		return errno;
	if ((size_t)written != requestLength)
		return B_IO_ERROR;

	uint8 expectedOpcode = request[0] + 1;
	bigtime_t deadline = system_time() + kAttTransactionTimeout;
	while (true) {
		uint8 pdu[kMaxPdu];
		size_t length = sizeof(pdu);
		status_t status = _ReadPdu(pdu, &length, deadline);
		if (status == B_TIMED_OUT) {
			TRACE_BT("GATT: transaction 0x%02x timed out, the ATT bearer is "
				"dead\n", request[0]);
			fDead = true;
			return B_TIMED_OUT;
		}
		if (status != B_OK)
			return status;

		if (pdu[0] == kAttNotification) {
			_DispatchNotification(pdu, length);
			continue;
		}

		if (pdu[0] == kAttErrorResponse) {
			// [opcode][request opcode][handle][error]
			if (length < 5 || pdu[1] != request[0]) {
				TRACE_BT("GATT: malformed or stray Error Response\n");
				continue;
			}
			fLastAttError = pdu[4];
			switch (fLastAttError) {
				case kAttErrorAttributeNotFound:
					return B_ENTRY_NOT_FOUND;
				case kAttErrorInsufficientAuthentication:
				case kAttErrorInsufficientEncryption:
					return B_PERMISSION_DENIED;
				case 0x06:	// Request Not Supported
					return B_NOT_SUPPORTED;
				default:
					return B_ERROR;
			}
		}

		if (pdu[0] == expectedOpcode) {
			if (length > *responseLength)
				return B_BAD_DATA;
			memcpy(response, pdu, length);
			*responseLength = length;
			return B_OK;
		}

		TRACE_BT("GATT: unexpected PDU 0x%02x, expected 0x%02x\n", pdu[0],
			expectedOpcode);
	}
}


/*!	One read is one ATT PDU (the channel keeps the boundaries). A deadline
	of 0 blocks for as long as it takes.
*/
status_t
GattClient::_ReadPdu(uint8* buffer, size_t* length, bigtime_t deadline)
{
	if (fDead || fSocket < 0)
		return ENOTCONN;

	while (true) {
		if (fAbortFlag != NULL && atomic_get(fAbortFlag) != 0) {
			fDead = true;
			return B_CANCELED;
		}
		bigtime_t slice = 0;
		if (deadline != 0) {
			slice = deadline - system_time();
			if (slice <= 0)
				return B_TIMED_OUT;
		}
		// with an abort flag, in short slices, so that it is seen while
		// blocked (also by ServeNotifications(), which has no deadline)
		if (fAbortFlag != NULL
			&& (slice == 0 || slice > kAbortPollInterval)) {
			slice = kAbortPollInterval;
		}
		timeval timeout = { 0, 0 };
		if (slice != 0) {
			timeout.tv_sec = slice / 1000000;
			timeout.tv_usec = slice % 1000000;
		}
		if (setsockopt(fSocket, SOL_SOCKET, SO_RCVTIMEO, &timeout,
				sizeof(timeout)) < 0) {
			return errno;
		}

		ssize_t received = recv(fSocket, buffer, *length, 0);
		if (received == 0) {
			fDead = true;
			return ENOTCONN;
		}
		if (received < 0) {
			if (errno == B_WOULD_BLOCK || errno == EAGAIN
				|| errno == ETIMEDOUT || errno == B_INTERRUPTED) {
				continue;
			}
			fDead = true;
			return errno;
		}

		*length = received;
		return B_OK;
	}
}


void
GattClient::_DispatchNotification(const uint8* pdu, size_t length)
{
	// [opcode][handle][value]
	if (length < 3) {
		TRACE_BT("GATT: dropping a malformed notification\n");
		return;
	}

	uint16 handle = read_le16(pdu + 1);
	for (int32 i = 0; i < fRegistrations.CountItems(); i++) {
		Registration* registration = fRegistrations.ItemAt(i);
		if (registration->handle == handle) {
			registration->hook(registration->cookie, pdu + 3, length - 3);
			return;
		}
	}
}
