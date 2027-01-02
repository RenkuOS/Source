/*
 * Copyright 2026, The RenkuOS authors.
 * Copyright 2026, R5OS Contributors.
 * SPDX-License-Identifier: MIT
 *
 * The fixed-channel sockets (BindFixed(), GetForFixed(), _BindFixed(),
 * _SendFixed()) and the checks of the connection parameters follow R5's
 * L2capEndpointLE.cpp (github.com/r5-operating-system/r5os c3a8499f30).
 */

/*!	\file l2cap_le.cpp
	\brief The fixed channels of Bluetooth Low Energy links (Core 5.4, Vol 3,
		Part A, 2.1): ATT and SMP as sockets, and the LE signaling channel.

	An L2CAP socket bound to a sockaddr_l2cap_le with the CID of ATT or SMP
	gets the PDUs of that channel from every LE link, each with the address
	of its link, and sends a PDU on the link sendto() names
	(<bluetooth/L2CAP/btL2CAP.h>). The design follows R5's: one socket per
	channel, for the program that runs GATT and pairing (bluetooth_server).

	While nobody holds a channel, a device still gets the answer the
	specification asks for: ATT requests "Request Not Supported", a pairing
	"Pairing Not Supported". Devices otherwise wait for an answer and give
	the link up after the 30 s transaction timeout.

	On the LE signaling channel, a Connection Parameter Update Request of a
	peripheral is accepted when its values are valid, and the link updated:
	input devices ask for short intervals, and stall when nobody answers.
*/


#include "L2capEndpoint.h"

#include <string.h>
#include <unistd.h>

#include <NetBufferUtilities.h>

#include <bluetooth/HCI/btHCI_command.h>
#include <btDebug.h>

#include "L2capEndpointManager.h"
#include "l2cap_internal.h"
#include "l2cap_signal.h"


// LE signaling commands (Vol 3, Part A, 4.20 and 4.21)
static const uint8 kConnectionParameterUpdateRequest = 0x12;
static const uint8 kConnectionParameterUpdateResponse = 0x13;
static const uint16 kParametersAccepted = 0x0000;
static const uint16 kParametersRejected = 0x0001;

// ATT (Vol 3, Part F, 3.4) and SMP (Vol 3, Part H, 3.3 and 3.5.5)
static const uint8 kATTErrorResponse = 0x01;
static const uint8 kATTHandleValueIndication = 0x1d;
static const uint8 kATTHandleValueConfirmation = 0x1e;
static const uint8 kATTCommandFlag = 0x40;
static const uint8 kATTRequestNotSupported = 0x06;
static const uint8 kSMPPairingRequest = 0x01;
static const uint8 kSMPPairingFailed = 0x05;
static const uint8 kSMPSecurityRequest = 0x0b;
static const uint8 kSMPPairingNotSupported = 0x05;

// the largest PDU sent on a fixed channel: an ATT MTU of 517 and more
static const size_t kMaximumFixedPDU = 1024;


/*!	Sends \a length bytes as one PDU on the fixed channel \a cid. */
static void
send_fixed(HciConnection* conn, uint16 cid, const void* data, size_t length)
{
	net_buffer* buffer = gBufferModule->create(32);
	if (buffer == NULL)
		return;

	status_t status = gBufferModule->append(buffer, data, length);
	if (status == B_OK) {
		NetBufferPrepend<l2cap_basic_header> header(buffer);
		status = header.Status();
		if (status == B_OK) {
			header->length = htole16(length);
			header->dcid = htole16(cid);
		}
	}
	if (status != B_OK) {
		gBufferModule->free(buffer);
		return;
	}

	buffer->type = conn->handle;
	// PostACL() frees the buffer if it fails
	btDevices->PostACL(conn->Hid, buffer);
}


/*!	What a peripheral may ask for (Vol 3, Part A, 4.20; Vol 6, Part B,
	4.5.1 and 4.5.2): an interval of 7.5 ms to 4 s, a latency below 500
	events, a supervision timeout of 100 ms to 32 s that is longer than the
	time the link may sleep.
*/
static bool
valid_connection_parameters(uint16 minimum, uint16 maximum, uint16 latency,
	uint16 timeout)
{
	if (minimum < 6 || maximum > 3200 || minimum > maximum)
		return false;
	if (latency > 499 || timeout < 10 || timeout > 3200)
		return false;
	// timeout * 10 ms > (1 + latency) * maximum * 1.25 ms * 2
	return (uint32)timeout * 4 > (uint32)(1 + latency) * maximum;
}


static void
update_connection(HciConnection* conn, const uint16* values)
{
	struct {
		hci_command_header					header;
		struct hci_cp_le_connection_update	update;
	} _PACKED command;
	command.header.opcode = B_HOST_TO_LENDIAN_INT16(
		PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_CONNECTION_UPDATE));
	command.header.clen = sizeof(command.update);
	command.update.handle = B_HOST_TO_LENDIAN_INT16(conn->handle);
	command.update.interval_min = B_HOST_TO_LENDIAN_INT16(values[0]);
	command.update.interval_max = B_HOST_TO_LENDIAN_INT16(values[1]);
	command.update.latency = B_HOST_TO_LENDIAN_INT16(values[2]);
	command.update.supervision_timeout = B_HOST_TO_LENDIAN_INT16(values[3]);
	command.update.min_ce_length = 0;
	command.update.max_ce_length = 0;

	net_buffer* buffer = gBufferModule->create(sizeof(command));
	if (buffer == NULL)
		return;
	if (gBufferModule->append(buffer, &command, sizeof(command)) == B_OK)
		btDevices->PostCommand(conn->Hid, buffer);
	// the driver copied it
	gBufferModule->free(buffer);
}


/*!	Whether an LE signaling \a code takes no answer: Command Reject, the
	responses (Core 5.4, Vol 3, Part A, 4) and the Flow Control Credit
	Indication. Everything else is a request.
*/
static bool
is_le_answer_or_indication(uint8 code)
{
	switch (code) {
		case 0x01:	// Command Reject
		case 0x07:	// Disconnection Response
		case 0x0b:	// Information Response
		case 0x13:	// Connection Parameter Update Response
		case 0x15:	// LE Credit Based Connection Response
		case 0x16:	// Flow Control Credit Indication
		case 0x18:	// Credit Based Connection Response
		case 0x1a:	// Credit Based Reconfigure Response
			return true;
		default:
			return false;
	}
}


/*!	A command on the LE signaling channel of \a conn, one per packet
	(Vol 3, Part A, 4). Takes the buffer.
*/
status_t
l2cap_handle_le_signaling(HciConnection* conn, net_buffer* buffer)
{
	l2cap_command_header header;
	if (gBufferModule->read(buffer, 0, &header, sizeof(header)) != B_OK
		|| buffer->size < sizeof(header) + le16toh(header.length)) {
		gBufferModule->free(buffer);
		return EMSGSIZE;
	}
	const uint16 length = le16toh(header.length);
	if (gL2capTrace) {
		dprintf("l2cap: LE in code %#x ident %u size %u\n", header.code,
			header.ident, length);
	}

	switch (header.code) {
		case kConnectionParameterUpdateRequest:
		{
			// interval minimum and maximum, latency, supervision timeout
			uint16 values[4];
			if (length < sizeof(values)
				|| gBufferModule->read(buffer, sizeof(header), values,
					sizeof(values)) != B_OK) {
				send_l2cap_command_reject(conn, header.ident,
					l2cap_command_reject::REJECTED_NOT_UNDERSTOOD, 0, 0, 0);
				break;
			}
			for (int i = 0; i < 4; i++)
				values[i] = le16toh(values[i]);
			const bool accept = valid_connection_parameters(values[0],
				values[1], values[2], values[3]);

			net_buffer* reply = gBufferModule->create(16);
			if (reply == NULL)
				break;
			uint16 result = htole16(accept
				? kParametersAccepted : kParametersRejected);
			if (gBufferModule->append(reply, &result, sizeof(result)) != B_OK) {
				gBufferModule->free(reply);
				break;
			}
			send_l2cap_command(conn, kConnectionParameterUpdateResponse,
				header.ident, reply);
			if (accept)
				update_connection(conn, values);
			break;
		}

		default:
			// a request for what is not served here (LE credit-based
			// channels); answers, rejects and indications need nothing.
			// The BR/EDR rule (even codes are requests) does not hold on
			// LE: 0x17 and 0x19 are requests, 0x16 is an indication.
			if (!is_le_answer_or_indication(header.code)) {
				send_l2cap_command_reject(conn, header.ident,
					l2cap_command_reject::REJECTED_NOT_UNDERSTOOD, 0, 0, 0);
			}
			break;
	}

	gBufferModule->free(buffer);
	return B_OK;
}


/*!	The answer to a PDU on a fixed channel nobody holds. Does not take the
	buffer.
*/
void
l2cap_answer_unserved(HciConnection* conn, uint16 cid, net_buffer* buffer)
{
	uint8 opcode;
	if (gBufferModule->read(buffer, 0, &opcode, sizeof(opcode)) != B_OK)
		return;

	if (cid == L2CAP_CID_ATT) {
		if (opcode == kATTHandleValueIndication) {
			send_fixed(conn, cid, &kATTHandleValueConfirmation, 1);
		} else if ((opcode & (kATTCommandFlag | 1)) == 0
			&& opcode != kATTHandleValueConfirmation) {
			// a request: opcode, handle (2), error
			const uint8 error[5] = { kATTErrorResponse, opcode, 0, 0,
				kATTRequestNotSupported };
			send_fixed(conn, cid, error, sizeof(error));
		}
	} else if (cid == L2CAP_CID_SMP
		&& (opcode == kSMPPairingRequest || opcode == kSMPSecurityRequest)) {
		const uint8 failed[2] = { kSMPPairingFailed, kSMPPairingNotSupported };
		send_fixed(conn, cid, failed, sizeof(failed));
	}
}


// #pragma mark - endpoint


status_t
L2capEndpoint::_BindFixed(const sockaddr* _address)
{
	const sockaddr_l2cap_le* address = (const sockaddr_l2cap_le*)_address;
	if (address->l2cap_family != AF_BLUETOOTH)
		return EAFNOSUPPORT;

	// the pairing and the GATT of every LE link go through them
	if (geteuid() != 0)
		return EPERM;

	MutexLocker _(fLock);
	if (fState != CLOSED)
		return EISCONN;

	status_t status = gL2capEndpointManager.BindFixed(this, *address);
	if (status != B_OK)
		return status;

	fState = BOUND;
	return B_OK;
}


/*!	One PDU to the LE link sendto() named. Takes the buffer on success; on an
	error it is still the caller's.
*/
status_t
L2capEndpoint::_SendFixed(net_buffer* buffer)
{
	ASSERT_LOCKED_MUTEX(&fLock);

	if (buffer->size == 0 || buffer->size > kMaximumFixedPDU)
		return EMSGSIZE;

	const sockaddr_l2cap_le* to
		= (const sockaddr_l2cap_le*)buffer->destination;
	if (to->l2cap_len != sizeof(sockaddr_l2cap_le)
		|| to->l2cap_family != AF_BLUETOOTH)
		return EDESTADDRREQ;

	// only the handle is used: the connection may go away meanwhile
	hci_id hid;
	uint16 handle;
	status_t status = btCoreData->LEHandleByDestination(to->l2cap_bdaddr,
		to->l2cap_bdaddr_type, &hid, &handle);
	if (status != B_OK)
		return status;

	// PostACL() frees what it is given also when it fails, and the socket
	// frees the buffer of a failed send: it gets a copy, so that the sender
	// can be told
	net_buffer* packet = gBufferModule->clone(buffer, false);
	if (packet == NULL)
		return ENOBUFS;
	{
		NetBufferPrepend<l2cap_basic_header> header(packet);
		if (header.Status() != B_OK) {
			gBufferModule->free(packet);
			return ENOBUFS;
		}
		header->length = htole16(packet->size - sizeof(l2cap_basic_header));
		header->dcid = htole16(fFixedChannel);
	}

	packet->type = handle;
	status = btDevices->PostACL(hid, packet);
	if (status == B_OK)
		gBufferModule->free(buffer);
	return status;
}


// #pragma mark - endpoint manager


status_t
L2capEndpointManager::BindFixed(L2capEndpoint* endpoint,
	const sockaddr_l2cap_le& address)
{
	const bdaddr_t anyAddr = BDADDR_ANY;
	if (memcmp(&address.l2cap_bdaddr, &anyAddr, sizeof(bdaddr_t)) != 0
		|| address.l2cap_psm != 0 || address.l2cap_mode != 0)
		return EINVAL;

	WriteLocker _(fBoundEndpointsLock);
	L2capEndpoint** slot;
	switch (address.l2cap_cid) {
		case L2CAP_CID_ATT:
			slot = &fFixedATT;
			break;
		case L2CAP_CID_SMP:
			slot = &fFixedSMP;
			break;
		default:
			return EINVAL;
	}
	if (*slot != NULL)
		return EADDRINUSE;

	memcpy(*endpoint->LocalAddress(), &address, sizeof(sockaddr_l2cap_le));
	endpoint->fFixedChannel = address.l2cap_cid;
	*slot = endpoint;
	gSocketModule->acquire_socket(endpoint->socket);
	return B_OK;
}


L2capEndpoint*
L2capEndpointManager::GetForFixed(uint16 cid)
{
	ReadLocker _(fBoundEndpointsLock);
	L2capEndpoint* endpoint = NULL;
	if (cid == L2CAP_CID_ATT)
		endpoint = fFixedATT;
	else if (cid == L2CAP_CID_SMP)
		endpoint = fFixedSMP;
	if (endpoint != NULL)
		gSocketModule->acquire_socket(endpoint->socket);
	return endpoint;
}
