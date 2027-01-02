/*
 * Copyright 2008 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#include "ConnectionInterface.h"


#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetooth/HCI/btHCI_transport.h>
#include <bluetooth/HCI/btHCI_command.h>
#include <bluetooth/HCI/btHCI_event.h>
#include <bluetooth/L2CAP/btL2CAP.h>

#define BT_DEBUG_THIS_MODULE
#include <btDebug.h>


int32 api_version = B_CUR_DRIVER_API_VERSION;


mutex sConnectionListLock = MUTEX_INITIALIZER("bt connection list");
DoublyLinkedList<HciConnection> sConnectionList;
net_buffer_module_info* gBufferModule = NULL;


inline bool
ExistConnectionByDestination(const bdaddr_t& destination, hci_id hid = -1)
{
	return ConnectionByDestination(destination, hid) != NULL;
}


inline bool
ExistConnectionByHandle(uint16 handle, hci_id hid)
{
	return ConnectionByHandle(handle, hid);
}


/*!	An LE link comes with LE Connection Complete, or with its enhanced form
	when the host asked for that one (LE Set Event Mask); both start the
	same way. It goes with Disconnection Complete, as a BR/EDR link does.
*/
static void
le_meta_event(bluetooth_device* ndev, const uint8* data, size_t length)
{
	if (length < 1 + sizeof(struct hci_ev_le_conn_complete)
		|| (data[0] != HCI_LE_SUBEVENT_CONN_COMPLETE
			&& data[0] != HCI_LE_SUBEVENT_ENHANCED_CONN_COMPLETE))
		return;

	const struct hci_ev_le_conn_complete* complete
		= (const struct hci_ev_le_conn_complete*)(data + 1);
	if (complete->status != BT_OK)
		return;

	uint16 handle = B_LENDIAN_TO_HOST_INT16(complete->handle) & 0x0fff;
	HciConnection* conn = AddConnection(handle, BT_LE_LINK,
		complete->peer_address, ndev->index);
	if (conn == NULL) {
		ERROR("%s: no memory for LE connection handle=%#x\n", __func__,
			handle);
		return;
	}
	conn->ndevice = ndev;
	conn->addressType = complete->peer_address_type;
	conn->encrypted = false;
	conn->authenticated = false;
	conn->securityFailed = false;

	// the source of what comes on its fixed channels
	sockaddr_l2cap_le* source = (sockaddr_l2cap_le*)&conn->address_dest;
	source->l2cap_len = sizeof(sockaddr_l2cap_le);
	source->l2cap_psm = 0;
	source->l2cap_cid = 0;
	source->l2cap_bdaddr_type = (complete->peer_address_type & 1) != 0
		? L2CAP_BDADDR_LE_RANDOM : L2CAP_BDADDR_LE_PUBLIC;
	source->l2cap_mode = 0;
	TRACE("%s: Registered LE connection handle=%#x\n", __func__, handle);
}


status_t
PostEvent(bluetooth_device* ndev, void* event, size_t size)
{
	struct hci_event_header* outgoingEvent = (struct hci_event_header*) event;
	status_t err;

	// Take actions on certain type of events.
	switch (outgoingEvent->ecode) {
		case HCI_EVENT_CONN_COMPLETE:
		{
			struct hci_ev_conn_complete* data
				= (struct hci_ev_conn_complete*)(outgoingEvent + 1);

			// TODO: XXX parse handle field
			if (data->status != BT_OK)
				break;

			HciConnection* conn = AddConnection(data->handle, BT_ACL,
				data->bdaddr, ndev->index);

			if (conn == NULL) {
				ERROR("%s: no memory for connection handle=%#x\n", __func__,
					data->handle);
				break;
			}
			conn->ndevice = ndev;
			conn->encrypted = data->encrypt_mode != 0;
			conn->authenticated = false;
			conn->securityFailed = false;
			atomic_set64(&conn->authenticatingUntil, 0);
			conn->securityRequests = 0;
			conn->encryptionRequests = 0;
			TRACE("%s: Registered connection handle=%#x\n", __func__,
				data->handle);
			break;
		}

		case HCI_EVENT_CMD_COMPLETE:
		{
			// after a reset the controller has no link any more, and tells
			// of none going away: their channels must not wait for them
			struct hci_ev_cmd_complete* data
				= (struct hci_ev_cmd_complete*)(outgoingEvent + 1);
			if (outgoingEvent->elen < sizeof(*data) + 1)
				break;
			if (data->opcode == B_HOST_TO_LENDIAN_INT16(
					PACK_OPCODE(OGF_CONTROL_BASEBAND, OCF_RESET))
				&& *(const uint8*)(data + 1) == BT_OK) {
				RemoveConnections(ndev->index);
			}

			// the size of the ACL packets on LE links: status, length (2),
			// count; a length of 0 shares the BR/EDR buffers, one no
			// controller may have is ignored
			uint16 opcode = B_LENDIAN_TO_HOST_INT16(data->opcode);
			const uint8* reply = (const uint8*)(data + 1);
			if ((opcode == PACK_OPCODE(OGF_LE_CONTROL, OCF_LE_READ_BUFFER_SIZE)
					|| opcode == PACK_OPCODE(OGF_LE_CONTROL,
						OCF_LE_READ_BUFFER_SIZE_V2))
				&& outgoingEvent->elen >= sizeof(*data) + 4
				&& reply[0] == BT_OK) {
				uint16 length = reply[1] | reply[2] << 8;
				if (length == 0 || length >= BT_LE_MINIMUM_PACKET)
					ndev->leMtu = length;
				TRACE("%s: LE ACL packets of %u bytes\n", __func__,
					ndev->leMtu);
			}
			break;
		}

		case HCI_EVENT_LE_META:
			le_meta_event(ndev, (const uint8*)(outgoingEvent + 1),
				outgoingEvent->elen);
			break;

		// the security of the links, for L2CAP
		case HCI_EVENT_PIN_CODE_REQ:
		case HCI_EVENT_LINK_KEY_REQ:
		case HCI_EVENT_IO_CAPABILITY_REQUEST:
		case HCI_EVENT_USER_CONFIRMATION_REQUEST:
		case HCI_EVENT_USER_PASSKEY_REQUEST:
		case HCI_EVENT_USER_PASSKEY_NOTIFICATION:
		{
			// all start with the address of the device
			if (outgoingEvent->elen < sizeof(bdaddr_t))
				break;
			HciConnection* conn = ConnectionByDestination(
				*(bdaddr_t*)(outgoingEvent + 1), ndev->index);
			if (conn == NULL)
				break;
			// a person may type a PIN or a passkey, or check a number
			bigtime_t duration
				= outgoingEvent->ecode == HCI_EVENT_LINK_KEY_REQ
					|| outgoingEvent->ecode == HCI_EVENT_IO_CAPABILITY_REQUEST
				? 10000000 : 60000000;
			atomic_set64(&conn->authenticatingUntil, system_time() + duration);
			break;
		}

		case HCI_EVENT_SIMPLE_PAIRING_COMPLETE:
		{
			struct hci_ev_simple_pairing_complete* data
				= (struct hci_ev_simple_pairing_complete*)(outgoingEvent + 1);
			if (outgoingEvent->elen < sizeof(*data))
				break;
			HciConnection* conn = ConnectionByDestination(data->bdaddr,
				ndev->index);
			if (conn != NULL && data->status != BT_OK) {
				conn->securityFailed = true;
				atomic_set64(&conn->authenticatingUntil, 0);
			}
			break;
		}

		case HCI_EVENT_AUTH_COMPLETE:
		{
			struct hci_ev_auth_complete* data
				= (struct hci_ev_auth_complete*)(outgoingEvent + 1);
			if (outgoingEvent->elen < sizeof(*data))
				break;
			HciConnection* conn = ConnectionByHandle(data->handle,
				ndev->index);
			if (conn == NULL)
				break;
			atomic_set64(&conn->authenticatingUntil, 0);
			if (data->status == BT_OK) {
				// after a refused key, a new pairing that succeeded
				conn->authenticated = true;
				conn->securityFailed = false;
			} else
				conn->securityFailed = true;
			break;
		}

		case HCI_EVENT_ENCRYPT_CHANGE:
		{
			struct hci_ev_encrypt_change* data
				= (struct hci_ev_encrypt_change*)(outgoingEvent + 1);
			if (outgoingEvent->elen < sizeof(*data))
				break;
			HciConnection* conn = ConnectionByHandle(data->handle,
				ndev->index);
			if (conn == NULL)
				break;
			atomic_set64(&conn->authenticatingUntil, 0);
			if (data->status == BT_OK) {
				conn->encrypted = data->encrypt != 0;
				if (conn->encrypted)
					conn->securityFailed = false;
			} else {
				conn->securityFailed = true;
				// an LE link whose encryption could not be started, or
				// started again, protects nothing
				if (conn->type == BT_LE_LINK)
					conn->encrypted = false;
			}
			break;
		}

		case HCI_EVENT_ENCRYPTION_KEY_REFRESH_COMPLETE:
			// status, handle
		{
			if (outgoingEvent->elen < 3)
				break;
			const uint8* data = (const uint8*)(outgoingEvent + 1);
			HciConnection* conn = ConnectionByHandle(
				(data[1] | data[2] << 8) & 0x0fff, ndev->index);
			// the link stays encrypted with a new key
			if (conn != NULL && data[0] == BT_OK) {
				conn->encrypted = true;
				conn->securityFailed = false;
				atomic_set64(&conn->authenticatingUntil, 0);
			} else if (conn != NULL && conn->type == BT_LE_LINK)
				conn->encrypted = false;
			break;
		}

		case HCI_EVENT_DISCONNECTION_COMPLETE:
		{
			struct hci_ev_disconnection_complete_reply* data;

			data = (struct hci_ev_disconnection_complete_reply*)
				(outgoingEvent + 1);

			RemoveConnection(data->handle, ndev->index);
			TRACE("%s: unRegistered connection handle=%#x\n", __func__,
				data->handle);
			break;
		}

	}

	// forward to bluetooth server
	port_id port = find_port(BT_USERLAND_PORT_NAME);
	if (port != B_NAME_NOT_FOUND) {

		err = write_port_etc(port, PACK_PORTCODE(BT_EVENT, ndev->index, -1),
			event, size, B_TIMEOUT, 1 * 1000 * 1000);

		if (err != B_OK)
			ERROR("%s: Error posting userland %s\n", __func__, strerror(err));

	} else {
		ERROR("%s: bluetooth_server not found for posting!\n", __func__);
		err = B_NAME_NOT_FOUND;
	}

	return err;
}


static status_t
bcd_std_ops(int32 op, ...)
{
	status_t status;

	switch (op) {
		case B_MODULE_INIT:
			new (&sConnectionList) DoublyLinkedList<HciConnection>;

			status = get_module(NET_BUFFER_MODULE_NAME,
				(module_info **)&gBufferModule);
			if (status != B_OK)
				return status;

			return B_OK;

		case B_MODULE_UNINIT:
			put_module(NET_BUFFER_MODULE_NAME);
			return B_OK;
	}

	return B_ERROR;
}


bluetooth_core_data_module_info sBCDModule = {
	{
		BT_CORE_DATA_MODULE_NAME,
		0,
		bcd_std_ops
	},
	PostEvent,
	AddConnection,
	// RemoveConnection,
	RemoveConnection,

	RouteConnection,

	ConnectionByHandle,
	ConnectionByDestination,

	allocate_command_ident,
	lookup_command_ident,
	free_command_ident,

	RemoveConnections,

	LinkType,
	LEHandleByDestination,
};


module_info* modules[] = {
	(module_info*)&sBCDModule,
	NULL
};
