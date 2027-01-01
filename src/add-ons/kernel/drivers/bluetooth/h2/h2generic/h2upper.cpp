/*
 * Copyright 2007 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * Copyright 2008 Mika Lindqvist, monni1995_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include "h2upper.h"

#include <string.h>

#include <bluetooth/bluetooth.h>
#include <bluetooth/HCI/btHCI_transport.h>
#include <kernel.h>

#include "h2debug.h"
#include "h2generic.h"
#include "h2flow.h"
#include "h2transactions.h"
#include "h2util.h"
#include "snet_buffer.h"


// a second of audio and then some: more means the controller stopped taking
// them
static const int32 kMaxQueuedAclPackets = 256;


// The lists are indexed by packet type, but there are only
// BT_DRIVER_TXCOVERAGE of them: BT_SCO (3) has none
static inline bool
tx_has_list(int type)
{
	return type >= 0 && type < BT_DRIVER_TXCOVERAGE && type != BT_EVENT;
}


static void*
tx_take(bt_usb_dev* bdev, int type)
{
	if (!tx_has_list(type))
		return NULL;
	mutex_lock(&bdev->txLock);
	void* item = list_remove_head_item(&bdev->nbuffersTx[type]);
	mutex_unlock(&bdev->txLock);
	return item;
}


static void update_acl_room(bt_usb_dev* bdev);


/*!	The first ACL packet whose link is not being secured and has room in the
	controller: one link pairing, or an LE link without room, does not stop
	the others. The packets of one link keep their order: once one is passed
	over for want of room, none of its link goes in this round, not even if
	room comes back meanwhile. What is queued for a link that went away is
	dropped on the way.
*/
static net_buffer*
tx_take_acl(bt_usb_dev* bdev)
{
	// the handles passed over: their later packets wait too
	uint16 held[ACL_FLOW_HANDLES];
	int32 left[ACL_FLOW_HANDLES];
	bool noRoom[ACL_FLOW_HANDLES];
	int32 heldCount = 0;
	bool dropped = false;

	mutex_lock(&bdev->txLock);
	net_buffer* nbuf = (net_buffer*)list_get_first_item(
		&bdev->nbuffersTx[BT_ACL]);
	while (nbuf != NULL) {
		uint8 header[2];
		uint16 handle = 0xffff;
		if (nb->read(nbuf, 0, header, sizeof(header)) == B_OK)
			handle = (header[0] | header[1] << 8) & 0x0fff;
		net_buffer* next = (net_buffer*)list_get_next_item(
			&bdev->nbuffersTx[BT_ACL], nbuf);

		if (acl_flow_lost(bdev, nbuf, handle)) {
			list_remove_item(&bdev->nbuffersTx[BT_ACL], nbuf);
			nb_destroy(nbuf);
			atomic_add(&bdev->aclQueued, -1);
			dropped = true;
			nbuf = next;
			continue;
		}

		int32 index = 0;
		while (index < heldCount && held[index] != handle)
			index++;
		if (index == heldCount || (!noRoom[index]
				&& acl_flow_overtakes(bdev, nbuf, &left[index]))) {
			const bool secured = !acl_flow_held(bdev, nbuf);
			bool none = false;
			// one that cannot be read goes out, as it always did
			if (secured && (handle == 0xffff
					|| !acl_flow_no_room(bdev, handle, &none)))
				break;
			if (none || index == ACL_FLOW_HANDLES) {
				// no room for any link, or more links held than counted:
				// wait for the first
				nbuf = NULL;
				break;
			}
			if (index == heldCount) {
				held[index] = handle;
				left[index] = 0;
				heldCount++;
			}
			noRoom[index] = secured;
			if (!secured)
				acl_flow_overtakes(bdev, nbuf, &left[index]);
		}
		nbuf = next;
	}
	if (nbuf != NULL)
		list_remove_item(&bdev->nbuffersTx[BT_ACL], nbuf);
	mutex_unlock(&bdev->txLock);
	if (dropped)
		update_acl_room(bdev);
	return nbuf;
}


/*!	Tells L2CAP how many more ACL packets the driver takes: it waits instead
	of having them dropped.
*/
static void
update_acl_room(bt_usb_dev* bdev)
{
	// device_close() forgets ndev under this lock before it is freed
	cpu_status state = disable_interrupts();
	acquire_spinlock(&bdev->aclFlowLock);
	if (bdev->ndev != NULL) {
		bdev->ndev->aclRoom = max_c(0,
			kMaxQueuedAclPackets - atomic_get(&bdev->aclQueued));
	}
	release_spinlock(&bdev->aclFlowLock);
	restore_interrupts(state);
}


static void
tx_put_back(bt_usb_dev* bdev, int type, void* item)
{
	mutex_lock(&bdev->txLock);
	list_insert_item_before(&bdev->nbuffersTx[type],
		list_get_first_item(&bdev->nbuffersTx[type]), item);
	mutex_unlock(&bdev->txLock);
}


static status_t
tx_add(bt_usb_dev* bdev, int type, void* item)
{
	if (!tx_has_list(type))
		return B_NOT_SUPPORTED;
	mutex_lock(&bdev->txLock);
	list_add_item(&bdev->nbuffersTx[type], item);
	bdev->nbuffersPendingTx[type]++;
	mutex_unlock(&bdev->txLock);
	return B_OK;
}


// TODO: split for commands and comunication (ACL & SCO)
void
sched_tx_processing(bt_usb_dev* bdev)
{
	net_buffer* nbuf;
	snet_buffer* snbuf;

	TRACE("%s: (%p)\n", __func__, bdev);

	// the device is closing: its transfers are being cancelled
	if (atomic_get(&bdev->txQuit) != 0)
		return;

	// SENDING first: whoever is processing goes round once more for us
	atomic_or((int32*)&bdev->state, SENDING);

	// one thread at a time: the USB completions call this too, when the
	// controller frees room for the ACL packets
	while (!TEST_AND_SET(&bdev->state, PROCESSING)) {
		do {
			atomic_and((int32*)&bdev->state, ~SENDING);

			// a command, when the controller takes one; one that could not
			// go is tried again by the thread a little later
			if (command_flow_take(bdev)) {
				snbuf = (snet_buffer*)tx_take(bdev, BT_COMMAND);
				if (snbuf == NULL)
					command_flow_give_back(bdev, false);
				else if (submit_tx_command(bdev, snbuf) != B_OK) {
					tx_put_back(bdev, BT_COMMAND, snbuf);
					command_flow_give_back(bdev, false);
				}
			}

			// ACL packets: one transfer on the bulk endpoint at a time. EHCI
			// gives each transfer a queue head of its own and their data
			// toggles from the last one completed: two in flight on the same
			// endpoint get their packets mixed, and a CSR controller refuses
			// the stream. The completion sends the next one. And only when
			// the controller has room for it (Number Of Completed Packets).
			if (atomic_test_and_set(&bdev->aclInFlight, 1, 0) == 0) {
				bool submitted = false;
				nbuf = tx_take_acl(bdev);
				if (nbuf != NULL) {
					if (!acl_flow_take(bdev, nbuf))
						tx_put_back(bdev, BT_ACL, nbuf);
					else if (submit_tx_acl(bdev, nbuf) != B_OK) {
						acl_flow_give_back(bdev, nbuf);
						tx_put_back(bdev, BT_ACL, nbuf);
					} else {
						submitted = true;
						atomic_add(&bdev->aclSent, 1);
						atomic_add(&bdev->aclQueued, -1);
						update_acl_room(bdev);
					}
				}
				if (!submitted)
					atomic_set(&bdev->aclInFlight, 0);
			}
		} while ((atomic_get((int32*)&bdev->state) & SENDING) != 0);

		atomic_and((int32*)&bdev->state, ~PROCESSING);

		// asked for between the last round and the end: another one
		if ((atomic_get((int32*)&bdev->state) & SENDING) == 0)
			break;
	}
}


#if 0
// DEPRECATED
status_t
post_packet_up(bt_usb_dev* bdev, bt_packet_t type, void* buf)
{
	status_t err = B_ERROR;

	debugf("Frame up type=%d\n", type);

	if (type == BT_EVENT) {
		snet_buffer* snbuf = (snet_buffer*)buf;
		btCoreData->PostEvent(bdev->ndev, snb_get(snbuf),
			(size_t)snb_size(snbuf));
		snb_park(&bdev->snetBufferRecycleTrash, snbuf);
		debugf("to btDataCore len=%d\n", snb_size(snbuf));
	} else {
		net_buffer* nbuf = (net_buffer*) buf;
		// No need to free the buffer at allocation is gonna be reused
		btDevices->receive_data(bdev->ndev, &nbuf);
		TRACE("to net_device\n");
	}

	return err;
}
#endif


status_t
send_packet(hci_id hid, bt_packet_t type, net_buffer* nbuf)
{
	bt_usb_dev* bdev = fetch_device(NULL, hid);
	status_t err = B_OK;

	if (bdev == NULL)
		return B_ERROR;

	// TODO: check if device is actually ready for this
	// TODO: Lock Device

	if (nbuf != NULL && atomic_get(&bdev->txQuit) != 0) {
		// the device is closing: nobody frees a packet refused
		nb_destroy(nbuf);
		return B_DEV_NOT_READY;
	}

	if (nbuf != NULL) {
		if (type != nbuf->protocol) // a bit strict maybe
			panic("Upper layer has not filled correctly a packet");

		switch (type) {
			case BT_ACL:
				// Should the controller stop taking packets, the data must
				// not pile up here until the memory runs out: past the limit
				// it is dropped (nobody frees a packet that was refused).
				// L2CAP signaling never is: it is little, and a lost request
				// or answer leaves a channel half open.
				if (acl_flow_drops(bdev, nbuf, atomic_get(&bdev->aclQueued)
						>= kMaxQueuedAclPackets)) {
					static int32 sDropped = 0;
					int32 dropped = atomic_add(&sDropped, 1) + 1;
					if (dropped <= 10 || dropped % 1000 == 0) {
						ERROR("%s: %" B_PRId32 " ACL packets waiting, one "
							"dropped (%" B_PRId32 " so far)\n", __func__,
							atomic_get(&bdev->aclQueued), dropped);
					}
					nb_destroy(nbuf);
					break;
				}
				err = tx_add(bdev, type, nbuf);
				if (err == B_OK) {
					atomic_add(&bdev->aclQueued, 1);
					update_acl_room(bdev);
				}
			break;
			case BT_COMMAND:
			case BT_SCO:
				err = tx_add(bdev, type, nbuf);
			break;
			default:
				ERROR("%s: Unknown packet type for sending %d\n", __func__,
					type);
				// TODO: free the net_buffer -> no, allow upper layer
				// handle it with the given error
				err = B_BAD_VALUE;
			break;
		}
	} else {
		TRACE("%s: tx sched provoked", __func__);
	}

	// TODO: check if device is actually ready for this
	// TODO: unlock device

	// sched in any case even if nbuf is null (provoke re-scheduling)
	sched_tx_processing(bdev);

	return err;
}


/*!	A command whose transfer failed: the controller did not get it. Sent
	again, once, before the others.
*/
void
command_resend(bt_usb_dev* bdev, snet_buffer* snbuf)
{
	tx_put_back(bdev, BT_COMMAND, snbuf);
	command_flow_give_back(bdev, true);
}


status_t
send_command(hci_id hid, snet_buffer* snbuf)
{
	bt_usb_dev* bdev = fetch_device(NULL, hid);
	status_t err = B_OK;

	if (bdev == NULL) {
		// the command is ours to free, as when the device is going away
		if (snbuf != NULL)
			snb_free(snbuf);
		return B_ERROR;
	}

	// TODO: check if device is actually ready for this
	// TODO: mutex

	if (snbuf != NULL && atomic_get(&bdev->txQuit) != 0) {
		snb_free(snbuf);
		return B_DEV_NOT_READY;
	}

	if (snbuf != NULL)
		tx_add(bdev, BT_COMMAND, snbuf);
	else {
		err = B_BAD_VALUE;
		TRACE("%s: tx sched provoked", __func__);
	}

	// TODO: check if device is actually ready for this
	// TODO: mutex

	/* sched in All cases even if nbuf is null (hidden way to provoke
	 * re-scheduling)
	 */
	sched_tx_processing(bdev);

	return err;
}
