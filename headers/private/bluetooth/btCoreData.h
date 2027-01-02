/*
 * Copyright 2008 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */
#ifndef _BTCOREDATA_H
#define _BTCOREDATA_H


#include <module.h>
#include <lock.h>
#include <util/DoublyLinkedList.h>
#include <util/VectorMap.h>
#include <net_datalink.h>
#include <net/if_dl.h>


#include <net_buffer.h>
#include <net_device.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_transport.h>
#include <l2cap.h>


#define BT_CORE_DATA_MODULE_NAME "bluetooth/btCoreData/v1"


typedef enum _connection_status {
	HCI_CONN_CLOSED,
	HCI_CONN_OPEN,
} connection_status;


// HciConnection::type: a BR/EDR link has the bt_packet_t value BT_ACL, an LE
// link (LE Connection Complete) this one, which is not an HCI value
#define BT_LE_LINK	0x10

// the smallest ACL packet a controller takes on an LE link (Core 5.4,
// Vol 4, Part E, 7.8.2)
#define BT_LE_MINIMUM_PACKET	27


#ifdef __cplusplus

struct HciConnection : DoublyLinkedListLinkImpl<HciConnection> {
	HciConnection(hci_id hid);
	virtual ~HciConnection();

	hci_id				Hid;
	bluetooth_device*	ndevice;
	bdaddr_t			destination;
	uint16				handle;
	int					type;
	uint16				mtu;
	connection_status	status;

	net_buffer*			currentRxPacket;
	ssize_t				currentRxExpectedLength;

	struct net_interface_address interface_address;
	struct sockaddr_dl address_dl;
	struct sockaddr_storage address_dest;

	void (*disconnect_hook)(HciConnection*);

	// Security of the link, followed from the events (security mode 4):
	// L2CAP opens the channels of the services that need it only once the
	// link is encrypted.
	bool				encrypted;
	bool				authenticated;
	bool				securityFailed;
	bigtime_t			authenticatingUntil;
		// a pairing or an authentication is under way until then; written
		// by the event thread and read by L2CAP with atomic_set64() and
		// atomic_get64(), as 64 bits can tear on 32-bit CPUs
	uint8				securityRequests;
	uint8				encryptionRequests;
		// asked for by L2CAP, as nobody else did

public:
	mutex			fLock;
	uint8			fNextIdent;
	VectorMap<uint8, void*> fInUseIdents;

	uint8			addressType;
		// of an LE link, as in LE Connection Complete: public 0, random 1
};

#else

struct HciConnection;

#endif


struct bluetooth_core_data_module_info {
	module_info info;

	status_t				(*PostEvent)(bluetooth_device* ndev, void* event,
								size_t size);

	// FIXME: We really shouldn't be passing out connection pointers at all...
	struct HciConnection*	(*AddConnection)(uint16 handle, int type,
								const bdaddr_t& dst, hci_id hid);

	// status_t				(*RemoveConnection)(bdaddr_t destination, hci_id hid);
	status_t				(*RemoveConnection)(uint16 handle, hci_id hid);

	// RouteConnection() and ConnectionByDestination() find BR/EDR links only:
	// a dual-mode device can have an LE link with the same address
	hci_id					(*RouteConnection)(const bdaddr_t& destination);

	struct HciConnection*	(*ConnectionByHandle)(uint16 handle, hci_id hid);
	struct HciConnection*	(*ConnectionByDestination)(
								const bdaddr_t& destination, hci_id hid);

	uint8					(*allocate_command_ident)(struct HciConnection* conn, void* associated);
	void*					(*lookup_command_ident)(struct HciConnection* conn, uint8 ident);
	bool					(*free_command_ident)(struct HciConnection* conn, uint8 ident);
		// false when the ident was freed already: whoever frees it releases
		// the reference its user took

	// all the connections of a controller that goes away
	void					(*RemoveConnections)(hci_id hid);

	// the type of the link of handle (BT_ACL, BT_LE_LINK), read under the
	// list lock; -1 when there is none
	int						(*LinkType)(uint16 handle, hci_id hid);

	// the controller and the handle of the LE link to destination, read
	// under the list lock; addressType is an L2CAP_BDADDR_* value, and
	// L2CAP_BDADDR_BREDR takes the first LE link to that address
	status_t				(*LEHandleByDestination)(
								const bdaddr_t& destination, uint8 addressType,
								hci_id* _hid, uint16* _handle);
};


inline bool ExistConnectionByDestination(const bdaddr_t& destination,
				hci_id hid);
inline bool ExistConnectionByHandle(uint16 handle, hci_id hid);


#endif // _BTCOREDATA_H
