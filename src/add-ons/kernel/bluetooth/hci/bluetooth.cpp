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
	128					// Some devices have sent chunks of 24 events(inquiry
						// result); and packets wait here while the thread
						// waits for the bluetooth_server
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


static bluetooth_device*
FindDeviceLocked(hci_id hid)
{
	DoublyLinkedList<bluetooth_device>::Iterator iterator
		= sDeviceList.GetIterator();

	while (iterator.HasNext()) {
		bluetooth_device* device = iterator.Next();
		if (device->index == hid)
			return device;
	}

	return NULL;
}


bluetooth_device*
FindDeviceByID(hci_id hid)
{
	MutexLocker _(sListLock);
	return FindDeviceLocked(hid);
}


/*!	The device, held for the caller until it calls ReleaseDevice():
	UnregisterDriver() does not free it before then. For the receive
	thread; the senders are kept apart from UnregisterDriver() by
	sSendLock.
*/
static bluetooth_device*
AcquireDevice(hci_id hid)
{
	MutexLocker _(sListLock);
	bluetooth_device* device = FindDeviceLocked(hid);
	if (device != NULL)
		atomic_add(&device->references, 1);
	return device;
}


static void
ReleaseDevice(bluetooth_device* device)
{
	atomic_add(&device->references, -1);
}


static int32 sDroppedPackets = 0;

// in the handler part of a receive port code: transfers of that type were
// dropped right before this one
static const uint16 kAfterGap = 1;


/*!	Called by the transport drivers, from wherever their data arrives: for
	USB radios that is the host controller's completion thread, which
	completes the transfers of every device on that controller. It must not
	wait. When the port is full the receive thread is not keeping up (it
	waits for a bluetooth_server that does not read its own port), and the
	packet is dropped.
	The next one that fits tells the receive thread of the gap, in the handler
	part of the code: what was gathered before it will never be completed. The
	transfers already queued are from before the gap, so a flag in the device
	alone would come too early for them.
*/
status_t
PostTransportPacket(hci_id hid, bt_packet_t type, void* data, size_t count)
{
	if ((uint32)type >= HCI_NUM_PACKET_TYPES)
		return B_BAD_VALUE;

	bluetooth_device* device = AcquireDevice(hid);
	if (device == NULL)
		return B_ERROR;

	uint32 code = 0;

	Bluetooth::CodeHandler::SetDevice(&code, hid);
	Bluetooth::CodeHandler::SetProtocol(&code, type);

	const int32 typeFlag = 1 << type;
	const bool afterGap = (atomic_and(&device->rxGaps, ~typeFlag) & typeFlag)
		!= 0;
	if (afterGap)
		Bluetooth::CodeHandler::SetHandler(&code, kAfterGap);

	status_t status = BluetoothRXPort->Trigger(code, data, count, 0);
	if (status != B_OK)
		atomic_or(&device->rxGaps, typeFlag);
	ReleaseDevice(device);

	if (status == B_WOULD_BLOCK || status == B_TIMED_OUT) {
		int32 dropped = atomic_add(&sDroppedPackets, 1) + 1;
		if ((dropped & (dropped - 1)) == 0) {
			// 1, 2, 4, 8, ...: enough to see it happen without a flood
			ERROR("%s: receive queue full, %" B_PRId32 " packets dropped so "
				"far\n", __func__, dropped);
		}
		status = B_BUSY;
	}
	return status;
}


/*!	Forgets what was gathered of a packet of that type: what follows starts
	a new packet.
*/
static void
ResetAssembly(bluetooth_device* device, bt_packet_t type)
{
	if (device->fBuffersRx[type] != NULL)
		gBufferModule->free(device->fBuffersRx[type]);
	device->fBuffersRx[type] = NULL;
	device->fExpectedPacketSize[type] = 0;
}


/*!	Puts what the transport driver hands over together into HCI packets.
	A transfer may hold several packets, and a packet may span transfers;
	it always starts at the start of one. The data comes from the device:
	what makes no sense is dropped, never trusted.
*/
status_t
Assemble(bluetooth_device* bluetoothDevice, bt_packet_t type, void* _data,
	size_t count)
{
	if (type != BT_EVENT && type != BT_ACL) {
		// Nothing above takes SCO data yet.
		return B_OK;
	}

	const uint8* data = (const uint8*)_data;
	while (count > 0) {
		net_buffer* nbuf = bluetoothDevice->fBuffersRx[type];

		if (nbuf == NULL) {
			// a new packet
			size_t expected;
			if (type == BT_EVENT) {
				if (count < HCI_EVENT_HDR_SIZE) {
					ERROR("%s: event of %" B_PRIuSIZE " bytes dropped\n",
						__func__, count);
					return EILSEQ;
				}
				const struct hci_event_header* header
					= (const struct hci_event_header*)data;
				expected = HCI_EVENT_HDR_SIZE + header->elen;

				if (count >= expected) {
					// the whole packet is here so it can be already posted.
					TRACE("%s: EVENT posted in HCI!!!\n", __func__);
					btCoreData->PostEvent(bluetoothDevice, (void*)data,
						expected);
					count -= expected;
					data += expected;
					continue;
				}
			} else {
				if (count < HCI_ACL_HDR_SIZE) {
					ERROR("%s: ACL packet of %" B_PRIuSIZE " bytes dropped\n",
						__func__, count);
					return EILSEQ;
				}
				const struct hci_acl_header* header
					= (const struct hci_acl_header*)data;
				expected = HCI_ACL_HDR_SIZE
					+ B_LENDIAN_TO_HOST_INT16(header->alen);
			}

			nbuf = gBufferModule->create(expected);
			if (nbuf == NULL) {
				// The rest of the packet, in later transfers, will not make
				// sense either; nothing better can be done without memory.
				return B_NO_MEMORY;
			}
			nbuf->protocol = type;
			bluetoothDevice->fBuffersRx[type] = nbuf;
			bluetoothDevice->fExpectedPacketSize[type] = expected;
		}

		// what the packet still needs, as much of it as is here
		const size_t chunk = min_c(
			bluetoothDevice->fExpectedPacketSize[type] - nbuf->size, count);
		if (gBufferModule->append(nbuf, data, chunk) != B_OK) {
			ResetAssembly(bluetoothDevice, type);
			return B_NO_MEMORY;
		}
		count -= chunk;
		data += chunk;

		if (nbuf->size < bluetoothDevice->fExpectedPacketSize[type]) {
			if (type == BT_ACL) {
				TRACE("%s: ACL Packet not filled size %" B_PRIu32
					" expected=%" B_PRIuSIZE "\n", __func__, nbuf->size,
					bluetoothDevice->fExpectedPacketSize[type]);
			}
			continue;
		}

		// The packet is complete.
		bluetoothDevice->fBuffersRx[type] = NULL;
		bluetoothDevice->fExpectedPacketSize[type] = 0;

		if (type == BT_EVENT) {
			// an event that came in pieces: posted like a whole one
			uint8 event[HCI_EVENT_HDR_SIZE + 255];
			const size_t size = nbuf->size;
			status_t status = gBufferModule->read(nbuf, 0, event, size);
			gBufferModule->free(nbuf);
			if (status == B_OK)
				btCoreData->PostEvent(bluetoothDevice, event, size);
		} else {
			// TODO: device descriptor has been fetched better not
			// pass id again
			TRACE("%s: ACL parsed in ACL!\n", __func__);
			AclAssembly(nbuf, bluetoothDevice->index);
		}
	}

	return B_OK;
}


status_t
HciPacketHandler(void* data, int32 code, size_t size)
{
	hci_id deviceId = Bluetooth::CodeHandler::Device(code);

	bluetooth_device* bluetoothDevice = AcquireDevice(deviceId);

	TRACE("%s: to assemble %" B_PRIuSIZE " bytes of 0x%" B_PRIx32 "\n",
		__func__, size, deviceId);

	if (bluetoothDevice == NULL) {
		// Typically what was still queued for a radio that has just been
		// closed. Nothing wants it now; the next packet may be for another.
		static int32 sUnmatched = 0;
		int32 unmatched = atomic_add(&sUnmatched, 1) + 1;
		if ((unmatched & (unmatched - 1)) == 0) {
			ERROR("%s: Device 0x%" B_PRIx32 " could not be matched (%"
				B_PRId32 " packets so far)\n", __func__, deviceId,
				unmatched);
		}
		return B_OK;
	}

	const bt_packet_t type = Bluetooth::CodeHandler::Protocol(code);
	if ((uint32)type >= HCI_NUM_PACKET_TYPES) {
		// the code comes with the port message: the type indexes fBuffersRx
		ReleaseDevice(bluetoothDevice);
		return B_BAD_VALUE;
	}

	if (Bluetooth::CodeHandler::Handler(code) == kAfterGap)
		ResetAssembly(bluetoothDevice, type);

	status_t status = Assemble(bluetoothDevice, type, data, size);
	ReleaseDevice(bluetoothDevice);
	return status;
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
	device->references = 0;
	device->rxGaps = 0;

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
		MutexLocker _(sListLock);
		device = FindDeviceLocked(id);

		if (device == NULL)
			return B_ERROR;

		sDeviceList.Remove(device);
	}

	// The receive thread may still be working on it (it may wait a moment for
	// the bluetooth_server). It uses the connections and may add one, so they
	// can only go once it is done.
	while (atomic_get(&device->references) > 0)
		snooze(1000);

	// The links of the controller go with it. Their connections point to the
	// device, and the channels on them would wait for data forever.
	if (btCoreData != NULL)
		btCoreData->RemoveConnections(id);

	// senders hold this lock while they use the device
	MutexLocker sendLocker(sSendLock);
	for (int index = 0; index < HCI_NUM_PACKET_TYPES; index++)
		ResetAssembly(device, (bt_packet_t)index);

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

	do {
		// Divide packet if big enough
		curr_frame = next_frame;

		if (curr_frame->size > device->mtu) {
			next_frame = curr_frame;
			curr_frame = gBufferModule->split(next_frame, device->mtu);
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
	MutexLocker sendLocker(sSendLock);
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
				// before the receive thread can look for a device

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

