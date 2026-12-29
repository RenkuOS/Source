/*
 * Copyright 2007 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 *
 * All rights reserved. Distributed under the terms of the MIT License.
 *
 */
#ifndef _H2GENERIC_H_
#define _H2GENERIC_H_


#include <net_buffer.h>
#include <net_device.h>

#include <OS.h>
#include <USB3.h>

#include <util/list.h>
#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_transport.h>

#include <btCoreData.h>

#include "snet_buffer.h"


// USB definitions for the generic device move to h2cfg
#define UDCLASS_WIRELESS	0xe0
#define UDSUBCLASS_RF		0x01
#define UDPROTO_BLUETOOTH	0x01

#define BLUETOOTH_DEVICE_TRANSPORT	"h2"
#define BLUETOOTH_DEVICE_NAME "generic"
#include "h2cfg.h"

#define USB_TYPE_CLASS			(0x01 << 5)  /// Check if it is in some other header
#define USB_TYPE_VENDOR			(0x02 << 5)

#define TOUCH(x) ((void)(x))

// Expecting nobody is gonna have 16 USB-BT dongles connected in their system
#define MAX_BT_GENERIC_USB_DEVICES	16

extern usb_module_info* usb;
extern bt_hci_module_info* hci;
extern struct bt_hci_module_info* btDevices;
extern struct net_buffer_module_info* nb;
extern struct bluetooth_core_data_module_info* btCoreData;

#define MAX_COMMAND_WINDOW 1
#define MAX_ACL_OUT_WINDOW 4
#define MAX_ACL_IN_WINDOW  1
#define MAX_SCO_IN_WINDOW 1

#define MAX_NUM_QUEUED_PACKETS 1
#define NUM_BUFFERS 1

// links whose ACL packets are counted apart, for when one goes away
#define ACL_FLOW_HANDLES 8

typedef struct acl_flow_slot {
	uint16		handle;
	int32		pending;	// sent, not yet completed
	bool		le;			// they were taken from the LE room
} acl_flow_slot;

// the room for ACL packets in the controller: the BR/EDR one and, when the
// controller has it, one of the LE links
typedef struct acl_pool {
	int32		credits;	// room left, what is sent counted off also while
							// the size is not known; below 0: a new size is
							// smaller than what is in flight
	int32		maxPackets;	// its size, 0: not known (BR/EDR, no limit then)
							// or none (LE)
	bigtime_t	noCreditsSince;
	bool		starvedTold;	// no credits for long, told
} acl_pool;

// a link of the controller, for holding its data while it is secured
typedef struct acl_link {
	bool		used;
	uint32		id;				// another for each link, never 0: the next
								// link can get the same handle
	uint16		handle;
	uint8		bdaddr[6];
	bigtime_t	holdUntil;
	int32		signalingLeft;	// bytes of an L2CAP signaling packet still
								// to go in its fragments
	bool		dropping;		// the L2CAP packet being queued is dropped
	bool		le;				// an LE link, counted in the LE buffers
} acl_link;

typedef struct bt_usb_dev bt_usb_dev;

struct bt_usb_dev {
	usb_device		dev;          /* opaque handle */
	hci_id					hdev; /* HCI device id*/
	bluetooth_device*		ndev;

	char			name[B_OS_NAME_LENGTH];
	bool			connected;    /* is the device plugged into the USB? */
	int32			open_count;   /* number of clients of the device */
	int32			num;          /* instance number of the device */

	sem_id			lock;         /* synchronize access to the device */
	sem_id			cmd_complete; /* To synchronize completitions */

	size_t			actual_len;   /* length of data returned by command */
	status_t		cmd_status;   /* result of command */

	uint8				ctrl_req;
	uint8				driver_info;
	uint32				state;
	bool				intel_firmware; /* needs Intel firmware download */

	bt_hci_statistics	stat;

	const	usb_endpoint_info*	bulk_in_ep;
			uint16				max_packet_size_bulk_in;
	const	usb_endpoint_info*	bulk_out_ep;
			uint16				max_packet_size_bulk_out;
			int32				bulk_out_clearing;
	const	usb_endpoint_info*	intr_in_ep;
			uint16				max_packet_size_intr_in;

	const usb_endpoint_info*	iso_in_ep;
		  uint16                max_packet_size_iso_in;
	const usb_endpoint_info*	iso_out_ep;
		  uint16                max_packet_size_iso_out;

	/* This so called rooms, are for dumping the USB RX frames
	 * and try to reuse the allocations. see util submodule
	 */
	struct list eventRoom;
	struct list aclRoom;
	struct list scoRoom;

	// Tx buffers: net_buffers for BT_ACL and snet_buffers for BT_COMMAND
	// in the same array
	struct list	nbuffersTx[BT_DRIVER_TXCOVERAGE];
	uint32		nbuffersPendingTx[BT_DRIVER_TXCOVERAGE];

	// Rx buffer
	net_buffer*		nbufferRx[BT_DRIVER_RXCOVERAGE];
	snet_buffer*	eventRx;

	// for who ever needs preallocated buffers: the buffers of the commands,
	// parked by the USB completions and fetched by the stack's threads
	struct list		snetBufferRecycleTrash;
	mutex			trashLock;

	// the TX lists are filled by the stack and emptied by
	// sched_tx_processing(), which the USB completions call too
	mutex			txLock;

	// HCI flow control of the ACL packets (h2flow.cpp): the packets that
	// waited for room are sent by this thread, not by the USB completion
	// that learns about the room, which must not queue transfers
	sem_id			txWakeUp;
	thread_id		txThread;
	int32			txQuit;
	spinlock		aclFlowLock;
	acl_pool		aclPool;
	acl_pool		lePool;			// one packet until LE Read Buffer Size
									// answers; size 0: LE links use aclPool
	uint32			lastLinkId;
	int32			aclInFlight;	// an ACL transfer queued to the USB stack
	int32			helperThreads;	// resend and recovery threads still running
	bigtime_t		aclHoldUntil;	// a link being secured, not known which
	int32			cmdCredits;		// commands the controller takes now
	bigtime_t		cmdSentAt;
	bool			cmdTaken;		// a credit was taken since the controller
									// last told how many it gives
	void*			cmdRetried;		// the command sent again once
	uint8			eventPart[2 + 255];	// an event cut by a transfer,
	size_t			eventPartLength;	// waiting for the rest
	int32			eventRxErrors;		// failed receives in a row
	int32			aclRxErrors;
	int32			aclSent;		// for the syslog: ACL packets sent,
	int32			aclCompleted;	// completed by the controller,
	int32			aclQueued;		// waiting in the driver
	bigtime_t		aclToldAt;
	uint16			aclMtu;
	bool			aclReported;		// to be told in the syslog
	acl_flow_slot	aclFlow[ACL_FLOW_HANDLES];
	acl_link		aclLinks[ACL_FLOW_HANDLES];

};

bt_usb_dev* fetch_device(bt_usb_dev* dev, hci_id hid);


static inline snet_buffer*
trash_fetch(bt_usb_dev* bdev, uint16 size)
{
	mutex_lock(&bdev->trashLock);
	snet_buffer* snbuf = snb_fetch(&bdev->snetBufferRecycleTrash, size);
	mutex_unlock(&bdev->trashLock);
	return snbuf;
}


static inline void
trash_park(bt_usb_dev* bdev, snet_buffer* snbuf)
{
	mutex_lock(&bdev->trashLock);
	snb_park(&bdev->snetBufferRecycleTrash, snbuf);
	mutex_unlock(&bdev->trashLock);
}


// atomic: the state is changed from the USB completions too
static inline uint32
TEST_AND_SET(uint32 *byte, uint32 bit_mask)
{
	return (atomic_or((int32*)byte, bit_mask) & bit_mask) != 0;
}


static inline uint32
TEST_AND_CLEAR(uint32* byte, uint32 bit_mask)
{
	return (atomic_and((int32*)byte, ~bit_mask) & bit_mask) != 0;
}


#endif
