/*
 * Copyright 2008, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 */

#include <new>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <KernelExport.h>
#include <lock.h>
#include <SupportDefs.h>
#include <util/AutoLock.h>
#include <util/DoublyLinkedList.h>

#include <net_buffer.h>
#include <net_device.h>
#include <net_stack.h>
#include <NetBufferUtilities.h>

#include <btDebug.h>
#include <btCoreData.h>
#include <btModules.h>
#include <CodeHandler.h>
#define KERNEL_LAND
#include <PortListener.h>
#undef KERNEL_LAND

#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_acl.h>
#include <bluetooth/HCI/btHCI_command.h>
#include <bluetooth/HCI/btHCI_event.h>
#include <bluetooth/HCI/btHCI_transport.h>
#include <bluetooth/HCI/btHCI_sco.h>
#include <bluetooth/bdaddrUtils.h>

#include "acl.h"


int32 api_version = B_CUR_DRIVER_API_VERSION;


typedef PortListener<void,
	HCI_MAX_FRAME_SIZE, // Event Body can hold max 255 + 2 header
	24					// Some devices have sent chunks of 24 events(inquiry result)
	> BluetoothRawDataPort;


// Modules references
net_buffer_module_info* gBufferModule = NULL;
struct bluetooth_core_data_module_info* btCoreData = NULL;

static mutex sListLock;
static sem_id sLinkChangeSemaphore;
static DoublyLinkedList<bluetooth_device> sDeviceList;

BluetoothRawDataPort* BluetoothRXPort;

// forward declarations
status_t HciPacketHandler(void* data, int32 code, size_t size);

// the smallest ACL packet a controller takes on an LE link (Core 5.4,
// Vol 4, Part E, 7.8.2)
static const uint16 kMinimumLEPacket = 27;


static bluetooth_device*
FindDeviceByIDLocked(hci_id hid)
{
	ASSERT_LOCKED_MUTEX(&sListLock);
	bluetooth_device* device;

	DoublyLinkedList<bluetooth_device>::Iterator iterator
		= sDeviceList.GetIterator();

	while (iterator.HasNext()) {
		device = iterator.Next();
		if (device->index == hid)
			return device;
	}

	return NULL;
}


bluetooth_device*
FindDeviceByID(hci_id hid)
{
	// drivers come and go while the list is walked
	MutexLocker _(&sListLock);
	return FindDeviceByIDLocked(hid);
}


status_t
PostTransportPacket(hci_id hid, bt_packet_t type, void* data, size_t count)
{
	uint32 code = 0;

	Bluetooth::CodeHandler::SetDevice(&code, hid);
	Bluetooth::CodeHandler::SetProtocol(&code, type);

	return BluetoothRXPort->Trigger(code, data, count);
}


status_t
Assemble(bluetooth_device* bluetoothDevice, bt_packet_t type, void* data,
	size_t count)
{
	net_buffer* nbuf = bluetoothDevice->fBuffersRx[type];

	size_t currentPacketLen = 0;

	while (count) {

		if (nbuf == NULL) {
			// new buffer incoming
			switch (type) {
				case BT_EVENT:
					if (count >= HCI_EVENT_HDR_SIZE) {
						struct hci_event_header* headerPacket
							= (struct hci_event_header*)data;
						bluetoothDevice->fExpectedPacketSize[type]
							= HCI_EVENT_HDR_SIZE + headerPacket->elen;

						if (count >= bluetoothDevice->fExpectedPacketSize[type]) {
							// the whole packet is here so it can be already posted.
							TRACE("%s: EVENT posted in HCI!!!\n", __func__);
							btCoreData->PostEvent(bluetoothDevice, data,
								bluetoothDevice->fExpectedPacketSize[type]);

						} else {
							nbuf = gBufferModule->create(
								bluetoothDevice->fExpectedPacketSize[type]);
							if (nbuf == NULL) {
								bluetoothDevice->fExpectedPacketSize[type] = 0;
								return B_NO_MEMORY;
							}
							bluetoothDevice->fBuffersRx[type] = nbuf;

							nbuf->protocol = type;
						}

					} else {
						// a header split over two transfers: nothing to
						// reassemble yet, the rest of it is dropped
						dprintf("bluetooth: split event header, %" B_PRIuSIZE
							" bytes dropped\n", count);
						return EILSEQ;
					}
					break;

				case BT_ACL:
					if (count >= HCI_ACL_HDR_SIZE) {
						struct hci_acl_header* headerPkt = (struct hci_acl_header*)data;

						bluetoothDevice->fExpectedPacketSize[type] = HCI_ACL_HDR_SIZE
							+ B_LENDIAN_TO_HOST_INT16(headerPkt->alen);

						nbuf = gBufferModule->create(
							bluetoothDevice->fExpectedPacketSize[type]);
						if (nbuf == NULL) {
							bluetoothDevice->fExpectedPacketSize[type] = 0;
							return B_NO_MEMORY;
						}
						bluetoothDevice->fBuffersRx[type] = nbuf;

						nbuf->protocol = type;
					} else {
						// a header split over two transfers: nothing to
						// reassemble yet, the rest of it is dropped
						dprintf("bluetooth: split ACL header, %" B_PRIuSIZE
							" bytes dropped\n", count);
						return EILSEQ;
					}
					break;

				case BT_SCO:
				default:
					// not reassembled: with no expected size, the loop
					// below would never consume the data
					return B_OK;
			}

			currentPacketLen = bluetoothDevice->fExpectedPacketSize[type];

		} else {
			// Continuation of a packet
			currentPacketLen = bluetoothDevice->fExpectedPacketSize[type] - nbuf->size;
		}
		if (nbuf != NULL) {
			currentPacketLen = min_c(currentPacketLen, count);

			gBufferModule->append(nbuf, data, currentPacketLen);

			if ((bluetoothDevice->fExpectedPacketSize[type] - nbuf->size) == 0) {

				switch (nbuf->protocol) {
					case BT_EVENT:
					{
						// the event came in pieces: post it from one piece
						// of memory, the whole event and not the last piece
						uint8 event[HCI_EVENT_HDR_SIZE + 255];
						size_t eventSize = nbuf->size;
						if (eventSize <= sizeof(event)
							&& gBufferModule->read(nbuf, 0, event, eventSize)
								== B_OK) {
							btCoreData->PostEvent(bluetoothDevice, event,
								eventSize);
						} else {
							dprintf("bluetooth: reassembled event dropped\n");
						}
						gBufferModule->free(nbuf);
						break;
					}
					case BT_ACL:
						// TODO: device descriptor has been fetched better not
						// pass id again
						TRACE("%s: ACL parsed in ACL!\n", __func__);
						AclAssembly(nbuf, bluetoothDevice->index);
						break;
					default:

						break;
				}

				bluetoothDevice->fBuffersRx[type] = nbuf = NULL;
				bluetoothDevice->fExpectedPacketSize[type] = 0;
			} else {
				if (type == BT_ACL) {
					TRACE("%s: ACL Packet not filled size %" B_PRIu32
						" expected=%" B_PRIuSIZE "\n", __func__, nbuf->size,
						bluetoothDevice->fExpectedPacketSize[type]);
				}
			}

		}
		// in case in the pipe there is info about the next buffer
		count -= currentPacketLen;
		data = (void*)((uint8*)data + currentPacketLen);
	}

	return B_OK;
}


status_t
HciPacketHandler(void* data, int32 code, size_t size)
{
	hci_id deviceId = Bluetooth::CodeHandler::Device(code);

	// the code comes with the port message: the type indexes fBuffersRx
	if ((uint32)Bluetooth::CodeHandler::Protocol(code) >= HCI_NUM_PACKET_TYPES)
		return B_BAD_VALUE;

	bluetooth_device* bluetoothDevice = FindDeviceByID(deviceId);

	TRACE("%s: to assemble %" B_PRIuSIZE " bytes of 0x%" B_PRIx32 "\n",
		__func__, size, deviceId);

	if (bluetoothDevice != NULL) {
		return Assemble(bluetoothDevice, Bluetooth::CodeHandler::Protocol(code),
			data, size);
	} else {
		ERROR("%s: Device 0x%" B_PRIx32 " could not be matched\n", __func__,
			deviceId);
	}

	return B_ERROR;
}


//	#pragma mark -


status_t
RegisterDriver(bt_hci_transport_hooks* hooks, bluetooth_device** _device)
{

	bluetooth_device* device = new (std::nothrow) bluetooth_device;
	if (device == NULL)
		return B_NO_MEMORY;

	for (int index = 0; index < HCI_NUM_PACKET_TYPES; index++) {
		device->fBuffersRx[index] = NULL;
		device->fExpectedPacketSize[index] = 0;
	}

	device->info = NULL; // not yet used
	device->hooks = hooks;
	device->aclRoom = -1;
	device->supportedPacketTypes = (HCI_DM1 | HCI_DH1 | HCI_HV1);
	device->linkMode = (HCI_LM_ACCEPT);
	device->mtu = L2CAP_MTU_MINIMUM; // TODO: ensure specs min value
	device->leMtu = kMinimumLEPacket;
		// until LE Read Buffer Size tells

	MutexLocker _(&sListLock);

	if (sDeviceList.IsEmpty())
		device->index = HCI_DEVICE_INDEX_OFFSET; // REVIEW: dev index
	else {
		device->index = (sDeviceList.Tail())->index + 1; // REVIEW!
		TRACE("%s: List not empty\n", __func__);
	}

	sDeviceList.Add(device);

	TRACE("%s: Device %" B_PRIx32 "\n", __func__, device->index);

	*_device = device;

	return B_OK;
}


// Held while a packet goes to a driver, and while a device goes away: the
// fragments of one packet stay together, and a device is not deleted under
// a sender.
static mutex sSendLock = MUTEX_INITIALIZER("bluetooth send");


status_t
UnregisterDriver(hci_id id)
{
	bluetooth_device* device;
	{
		// found and taken out under the lock: no one finds it afterwards
		MutexLocker _(&sListLock);
		device = FindDeviceByIDLocked(id);

		if (device == NULL)
			return B_ERROR;

		sDeviceList.Remove(device);
	}

	// The links of the controller go with it. Their connections point to the
	// device, and the channels on them would wait for data forever.
	if (btCoreData != NULL)
		btCoreData->RemoveConnections(id);

	// senders hold this lock while they use the device
	MutexLocker sendLocker(sSendLock);

	delete device;

	return B_OK;
}


status_t
PostCommand(hci_id hciId, net_buffer* buffer)
{
	if (buffer == NULL)
		panic("passing null buffer");

	MutexLocker sendLocker(sSendLock);
	bluetooth_device* device = FindDeviceByID(hciId);
	if (device == NULL) {
		ERROR("%s: No device 0x%" B_PRIx32 "\n", __func__, hciId);
		return B_ERROR;
	}

	buffer->protocol = BT_COMMAND;

	return device->hooks->SendCommand(hciId, buffer);
}


// PostACL
status_t
PostACL(hci_id hciId, net_buffer* buffer)
{
	net_buffer* curr_frame = NULL;
	net_buffer* next_frame = buffer;
	uint8 flag = HCI_ACL_PACKET_START;

	if (buffer == NULL)
		panic("passing null buffer");

	uint16 handle = buffer->type; // TODO: CodeHandler
	// looked up before the send lock: the two locks are never held together
	const bool le = btCoreData->LinkType(handle, hciId) == BT_LE_LINK;

	// The fragments of one packet go one after the other: L2CAP sends its
	// data from the timer thread and its signaling from the receiving one,
	// and fragments mixed are packets lost at the other side.
	MutexLocker sendLocker(sSendLock);
	bluetooth_device* device = FindDeviceByID(hciId);

	if (device == NULL) {
		// on every error the packet is freed here, not by the caller
		ERROR("%s: No device 0x%" B_PRIx32 "\n", __func__, hciId);
		gBufferModule->free(buffer);
		return B_ERROR;
	}

	TRACE("%s: index 0x%" B_PRIx32 " try to send bt packet of %" B_PRIu32
		" bytes (flags 0x%" B_PRIx32 "):\n", __func__, device->index,
		buffer->size, buffer->flags);

	// An LE link has buffers of its own size, unless they are shared with
	// BR/EDR, and takes only the non-flushable start: the flushable one
	// BR/EDR uses is refused there.
	uint16 mtu = device->mtu;
	if (le) {
		if (device->leMtu != 0)
			mtu = device->leMtu;
		flag = HCI_ACL_PACKET_START_NO_FLUSH;
	}

	do {
		// Divide packet if big enough
		curr_frame = next_frame;

		if (curr_frame->size > mtu) {
			next_frame = curr_frame;
			curr_frame = gBufferModule->split(next_frame, mtu);
			if (curr_frame == NULL) {
				// what is left of the packet goes nowhere
				gBufferModule->free(next_frame);
				return B_NO_MEMORY;
			}
		} else {
			next_frame = NULL;
		}

		// Attach acl header
		{
			NetBufferPrepend<struct hci_acl_header> bufferHeader(curr_frame);
			status_t status = bufferHeader.Status();
			if (status < B_OK) {
				// the rest would reach the other side as a packet with a
				// hole: the whole packet is dropped
				gBufferModule->free(curr_frame);
				if (next_frame != NULL)
					gBufferModule->free(next_frame);
				return status;
			}

			bufferHeader->handle = pack_acl_handle_flags(handle, flag, 0);
			bufferHeader->alen = curr_frame->size - sizeof(struct hci_acl_header);
		}

		// Send to driver
		curr_frame->protocol = BT_ACL;

		TRACE("%s: Tolower nbuf %p!\n", __func__, curr_frame);
		// We could pass a cookie and avoid the driver fetch the Id
		device->hooks->SendACL(device->index, curr_frame);
		flag = HCI_ACL_PACKET_FRAGMENT;

	} while (next_frame != NULL);

	return B_OK;
}


status_t
PostSCO(hci_id hciId, net_buffer* buffer)
{
	bluetooth_device* device = FindDeviceByID(hciId);

	if (device == NULL) {
		ERROR("%s: No device 0x%" B_PRIx32 "\n", __func__, hciId);
		return B_ERROR;
	}

	buffer->protocol = BT_SCO;

	return device->hooks->SendSCO(hciId, buffer);
}


status_t
PostESCO(hci_id hciId, net_buffer* buffer)
{
	return B_ERROR;
}


static int
dump_bluetooth_devices(int argc, char** argv)
{
	bluetooth_device*	device;

	DoublyLinkedList<bluetooth_device>::Iterator iterator
		= sDeviceList.GetIterator();

	while (iterator.HasNext()) {
		device = iterator.Next();
		kprintf("\tindex=%" B_PRIx32 " @%p hooks=%p\n", device->index,
			device, device->hooks);
	}

	return 0;
}


static status_t
bluetooth_std_ops(int32 op, ...)
{
	switch (op) {
		case B_MODULE_INIT:
		{
			status_t status;

			status = get_module(NET_BUFFER_MODULE_NAME,
				(module_info**)&gBufferModule);

			if (status < B_OK) {
				panic("no way Dude we need that!");
				return status;
			}

			status = get_module(BT_CORE_DATA_MODULE_NAME,
				(module_info**)&btCoreData);
			if (status < B_OK) {
				ERROR("%s: problem getting bt core data module\n", __func__);
				return status;
			}

			new (&sDeviceList) DoublyLinkedList<bluetooth_device>;
				// static C++ objects are not initialized in the module startup
			mutex_init(&sListLock, "bluetooth devices");
				// before the RX thread may look for a device

			BluetoothRXPort = new BluetoothRawDataPort(BT_RX_PORT_NAME,
				(BluetoothRawDataPort::port_listener_func)&HciPacketHandler);

			if (BluetoothRXPort->Launch() != B_OK) {
				ERROR("%s: RX thread creation failed!\n", __func__);
				// we Cannot do much here ... avoid registering
			} else {
				TRACE("%s: RX thread launched!\n", __func__);
			}

			sLinkChangeSemaphore = create_sem(0, "bt sem");
			if (sLinkChangeSemaphore < B_OK) {
				put_module(NET_STACK_MODULE_NAME);
				ERROR("%s: Link change semaphore failed\n", __func__);
				return sLinkChangeSemaphore;
			}

			// status = InitializeAclConnectionThread();
			ERROR("%s: Connection Thread error\n", __func__);

			add_debugger_command("btLocalDevices", &dump_bluetooth_devices,
				"Lists Bluetooth LocalDevices registered in the Stack");

			return B_OK;
		}

		case B_MODULE_UNINIT:
		{
			delete_sem(sLinkChangeSemaphore);

			mutex_destroy(&sListLock);
			put_module(NET_BUFFER_MODULE_NAME);
			put_module(NET_STACK_MODULE_NAME);
			put_module(BT_CORE_DATA_MODULE_NAME);
			remove_debugger_command("btLocalDevices", &dump_bluetooth_devices);
			// status_t status = QuitAclConnectionThread();

			return B_OK;
		}

		default:
			return B_ERROR;
	}
}


bt_hci_module_info sBluetoothModule = {
	{
		BT_HCI_MODULE_NAME, 
		B_KEEP_LOADED, 
		bluetooth_std_ops
	}, 
	RegisterDriver, 
	UnregisterDriver,
	FindDeviceByID, 
	PostTransportPacket, 
	PostCommand, 
	PostACL, 
	PostSCO, 
	PostESCO
};


module_info* modules[] = {
	(module_info*)&sBluetoothModule,
	NULL
};

