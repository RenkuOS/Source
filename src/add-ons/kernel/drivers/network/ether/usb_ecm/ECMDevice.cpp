/*
	Driver for USB Ethernet Control Model devices
	Copyright (C) 2008 Michael Lotz <mmlr@mlotz.ch>
	Distributed under the terms of the MIT license.
*/
#include <ether_driver.h>
#include <net/if_media.h>
#include <string.h>
#include <stdlib.h>

#include <kernel.h>
#include <util/AutoLock.h>

#include "ECMDevice.h"
#include "Driver.h"


static const uint32 kNotifyBufferSize = 64;
// how long a device may take to report its link before one is assumed
static const bigtime_t kLinkReportTimeout = 5000000;
static const bigtime_t kCallbackTimeout = 5000000;


// SetEthernetPacketFilter bits (USB CDC ECM 1.2, table 8)
#define ECM_FILTER_ALL_MULTICAST	0x02
#define ECM_FILTER_DIRECTED			0x04
#define ECM_FILTER_BROADCAST		0x08


/*!	Read() and Write() get kernel buffers from the network stack, but whoever
	opens the device in userland passes in userland ones.
*/
static status_t
copy_data(void *to, const void *from, size_t length)
{
	if (IS_USER_ADDRESS(to) || IS_USER_ADDRESS(from))
		return user_memcpy(to, from, length);

	memcpy(to, from, length);
	return B_OK;
}


ECMDevice::ECMDevice(usb_device device)
	:	fStatus(B_ERROR),
		fOpen(false),
		fRemoved(false),
		fInsideNotify(0),
		fNotifyQueued(0),
		fOpening(0),
		fDevice(device),
		fControlInterfaceIndex(0),
		fDataInterfaceIndex(0),
		fMACAddressIndex(0),
		fMaxSegmentSize(0),
		fNotifyEndpoint(0),
		fReadEndpoint(0),
		fWriteEndpoint(0),
		fQueueLength(1),
		fWriteMaxPacketSize(0),
		fBufferSize(0),
		fTransfersEnabled(false),
		fReadDoneSem(-1),
		fReadHead(0),
		fReadsQueued(0),
		fReadRetry(false),
		fWriteFreeSem(-1),
		fWriteNext(0),
		fWriteState(kWriteReady),
		fNotifyBuffer(NULL),
		fNotifyBufferLength(0),
		fLinkStateChangeSem(-1),
		fHasConnection(false),
		fConnectionNotified(false),
		fLinkReported(false),
		fOpenTime(0),
		fDownstreamSpeed(0),
		fUpstreamSpeed(0),
		fReceiveMulticast(false)
{
	mutex_init(&fReadLock, DRIVER_NAME" read");
	mutex_init(&fWriteLock, DRIVER_NAME" write");
	memset(fReadSlots, 0, sizeof(fReadSlots));
	memset(fWriteBuffers, 0, sizeof(fWriteBuffers));

	const usb_device_descriptor *deviceDescriptor
		= gUSBModule->get_device_descriptor(device);

	if (deviceDescriptor == NULL) {
		TRACE_ALWAYS("failed to get device descriptor\n");
		return;
	}

	fVendorID = deviceDescriptor->vendor_id;
	fProductID = deviceDescriptor->product_id;

	fNotifyBuffer = (uint8 *)malloc(kNotifyBufferSize);
	if (fNotifyBuffer == NULL) {
		TRACE_ALWAYS("out of memory for notify buffer allocation\n");
		return;
	}

	fReadDoneSem = create_sem(0, DRIVER_NAME"_read_done");
	if (fReadDoneSem < B_OK) {
		TRACE_ALWAYS("failed to create read sem\n");
		return;
	}

	if (_IsOnXHCI())
		fQueueLength = kMaxQueuedTransfers;

	fWriteFreeSem = create_sem(fQueueLength, DRIVER_NAME"_write_free");
	if (fWriteFreeSem < B_OK) {
		TRACE_ALWAYS("failed to create write sem\n");
		return;
	}

	if (_SetupDevice() != B_OK) {
		TRACE_ALWAYS("failed to setup device\n");
		return;
	}

	if (_AllocateBuffers() != B_OK) {
		TRACE_ALWAYS("out of memory for the transfer buffers\n");
		return;
	}

	if (_ReadMACAddress(fDevice, fMACAddress) != B_OK) {
		TRACE_ALWAYS("failed to read mac address\n");
		return;
	}

	fStatus = B_OK;
}


ECMDevice::~ECMDevice()
{
	if (fReadDoneSem >= B_OK)
		delete_sem(fReadDoneSem);
	if (fWriteFreeSem >= B_OK)
		delete_sem(fWriteFreeSem);

	for (int32 i = 0; i < fQueueLength; i++) {
		free(fReadSlots[i].buffer);
		free(fWriteBuffers[i]);
	}
	free(fNotifyBuffer);

	mutex_destroy(&fReadLock);
	mutex_destroy(&fWriteLock);
}


/*!	The transfers were cancelled in Close() or Removed(), but a callback may
	still be on its way. Must be called before the device is deleted; it has to
	stay if this returns false.
	A transfer never returns if its pipe was destroyed under it, as happens when
	a program sets another alternate interface through usb_raw. Without the
	timeout, unplugging the device would then block all USB hotplugging.
*/
bool
ECMDevice::WaitForCallbacks()
{
	const bigtime_t deadline = system_time() + kCallbackTimeout;

	while (atomic_get(&fNotifyQueued) != 0 || atomic_get(&fInsideNotify) != 0) {
		if (system_time() > deadline)
			return false;
		snooze(100);
	}

	if (fReadsQueued > 0 && acquire_sem_etc(fReadDoneSem, fReadsQueued,
			B_ABSOLUTE_TIMEOUT, deadline) != B_OK) {
		return false;
	}
	return acquire_sem_etc(fWriteFreeSem, fQueueLength, B_ABSOLUTE_TIMEOUT,
		deadline) == B_OK;
}


status_t
ECMDevice::Open()
{
	// a second open at the same time would replace the pipes of the first one
	if (atomic_test_and_set(&fOpening, 1, 0) != 0)
		return B_BUSY;

	status_t status = _Open();
	atomic_set(&fOpening, 0);
	return status;
}


status_t
ECMDevice::_Open()
{
	if (fOpen)
		return B_BUSY;
	if (fRemoved)
		return B_ERROR;

	// reset the device by switching the data interface to the disabled first
	// interface and then enable it by setting the second actual data interface
	const usb_configuration_info *config
		= gUSBModule->get_configuration(fDevice);

	gUSBModule->set_alt_interface(fDevice,
		&config->interface[fDataInterfaceIndex].alt[0]);

	// The control interface comes before the data interface is enabled: the
	// device may report its link right then, and setting the control interface
	// afterwards could drop that report.
	config = gUSBModule->get_configuration(fDevice);
	gUSBModule->set_alt_interface(fDevice,
		&config->interface[fControlInterfaceIndex].alt[0]);

	// update to the changed config
	config = gUSBModule->get_configuration(fDevice);
	gUSBModule->set_alt_interface(fDevice,
		&config->interface[fDataInterfaceIndex].alt[1]);

	// update again
	config = gUSBModule->get_configuration(fDevice);

	// Setting an alternate interface replaces the pipes of that interface, so
	// the notification endpoint found in _SetupDevice() is gone now.
	usb_interface_info *control
		= config->interface[fControlInterfaceIndex].active;
	if (control->endpoint_count == 0) {
		TRACE_ALWAYS("the control interface has no notification endpoint\n");
		return B_ERROR;
	}
	fNotifyEndpoint = control->endpoint[0].handle;

	usb_interface_info *interface = config->interface[fDataInterfaceIndex].active;
	if (interface->endpoint_count < 2) {
		TRACE_ALWAYS("setting the data alternate interface failed\n");
		return B_ERROR;
	}

	if (!(interface->endpoint[0].descr->endpoint_address & USB_ENDPOINT_ADDR_DIR_IN))
		fWriteEndpoint = interface->endpoint[0].handle;
	else
		fReadEndpoint = interface->endpoint[0].handle;

	if (interface->endpoint[1].descr->endpoint_address & USB_ENDPOINT_ADDR_DIR_IN)
		fReadEndpoint = interface->endpoint[1].handle;
	else
		fWriteEndpoint = interface->endpoint[1].handle;

	if (fReadEndpoint == 0 || fWriteEndpoint == 0) {
		TRACE_ALWAYS("no read and write endpoints found\n");
		return B_ERROR;
	}

	for (int32 i = 0; i < 2; i++) {
		usb_endpoint_descriptor *descriptor = interface->endpoint[i].descr;
		if ((descriptor->endpoint_address & USB_ENDPOINT_ADDR_DIR_IN) == 0)
			fWriteMaxPacketSize = descriptor->max_packet_size & 0x7ff;
	}
	if (fWriteMaxPacketSize == 0) {
		TRACE_ALWAYS("invalid packet size\n");
		return B_ERROR;
	}

	// The cable may have changed while the device was closed: start without a
	// link and let the device report it.
	fHasConnection = false;
	fConnectionNotified = false;
	fLinkReported = false;
	fOpenTime = system_time();
	fDownstreamSpeed = fUpstreamSpeed = 0;

	// Removed() waits for this as for the callback, and cancels afterwards
	atomic_add(&fInsideNotify, 1);
	if (fRemoved) {
		atomic_add(&fInsideNotify, -1);
		return B_ERROR;
	}

	// the callback only queues the next notification while the device is open
	atomic_set(&fNotifyQueued, 1);
	fOpen = true;
	if (gUSBModule->queue_interrupt(fNotifyEndpoint, fNotifyBuffer,
		fNotifyBufferLength, _NotifyCallback, this) != B_OK) {
		// we cannot use notifications - hardcode to active connection
		TRACE_ALWAYS("cannot queue notifications, assuming a connection\n");
		atomic_set(&fNotifyQueued, 0);
		fHasConnection = true;
		fDownstreamSpeed = 1000 * 1000 * 10; // 10Mbps
		fUpstreamSpeed = 1000 * 1000 * 10; // 10Mbps
	}
	atomic_add(&fInsideNotify, -1);

	// switching the alternate settings may have reset the packet filter
	if (fReceiveMulticast)
		_EnableMulticast();

	// the device should now be ready
	_EnableTransfers(true);
	return B_OK;
}


status_t
ECMDevice::Close()
{
	if (fRemoved) {
		fOpen = false;
		return B_OK;
	}

	// A notification that is queued while the endpoint is being cancelled can
	// get lost without its callback, so stop queueing them first.
	fOpen = false;
	while (atomic_add(&fInsideNotify, 0) != 0)
		snooze(100);

	_EnableTransfers(false);
	gUSBModule->cancel_queued_transfers(fNotifyEndpoint);
	gUSBModule->cancel_queued_transfers(fReadEndpoint);
	gUSBModule->cancel_queued_transfers(fWriteEndpoint);

	// put the device into non-connected mode again by switching the data
	// interface to the disabled alternate
	const usb_configuration_info *config
		= gUSBModule->get_configuration(fDevice);

	gUSBModule->set_alt_interface(fDevice,
		&config->interface[fDataInterfaceIndex].alt[0]);

	return B_OK;
}


status_t
ECMDevice::Free()
{
	return B_OK;
}


status_t
ECMDevice::Read(uint8 *buffer, size_t *numBytes)
{
	const size_t bufferLength = *numBytes;
	*numBytes = 0;

	while (true) {
		status_t result = _QueueReads();
		if (result != B_OK)
			return result;

		// Another reader may take the last queued transfer, so look again once
		// in a while whether there is still one to wait for.
		result = acquire_sem_etc(fReadDoneSem, 1,
			B_CAN_INTERRUPT | B_RELATIVE_TIMEOUT, 1000000);
		if (result == B_TIMED_OUT)
			continue;
		if (result != B_OK)
			return result;

		MutexLocker locker(fReadLock);

		// Reads complete in the order they were queued. But when the later ones
		// are cancelled, their callbacks can overtake the one of a read that
		// is just being finished: wait for that.
		read_slot &slot = fReadSlots[fReadHead];
		const status_t status = atomic_get(&slot.status);
		if (status == B_BUSY) {
			release_sem(fReadDoneSem);
			locker.Unlock();
			result = snooze_etc(100, B_SYSTEM_TIMEBASE,
				B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT);
			if (result == B_INTERRUPTED)
				return result;
			continue;
		}

		fReadHead = (fReadHead + 1) % fQueueLength;
		fReadsQueued--;

		if (status == B_OK && slot.retry)
			fReadRetry = false;

		if (status == B_OK && !slot.stale) {
			const size_t length = min_c(slot.length, bufferLength);
			result = copy_data(buffer, slot.buffer, length);
			if (result == B_OK)
				*numBytes = length;
			return result;
		}

		// Removed() needs the lock to disable the transfers, and requests to a
		// device that is gone can take five seconds each, so check both.
		if (!fTransfersEnabled || fRemoved)
			return fRemoved ? B_DEVICE_NOT_FOUND : B_CANCELED;

		if (slot.stale || status == B_CANCELED) {
			// left over from before the device was closed, or cancelled below
			continue;
		}

		TRACE_ALWAYS("read error: %s\n", strerror(status));
		// Clearing the halt restarts the endpoint, so the other transfers have
		// to be off it by then. It also resets the data toggle (sequence number
		// with USB 3) of the device, but that of the controller has moved on if
		// any of them ran after the error. The next read then loses a packet or
		// fails, and puts it right if it is the only one queued.
		fReadRetry = true;
		gUSBModule->cancel_queued_transfers(fReadEndpoint);
		result = gUSBModule->clear_feature(fReadEndpoint,
			USB_FEATURE_ENDPOINT_HALT);
		if (result != B_OK)
			TRACE_ALWAYS("failed to clear halt state on read\n");
		return result;
	}
}


status_t
ECMDevice::Write(const uint8 *buffer, size_t *numBytes)
{
	const size_t length = *numBytes;
	*numBytes = 0;

	// one byte is reserved for the padding
	if (length >= fBufferSize)
		return B_BAD_VALUE;

	status_t result = acquire_sem_etc(fWriteFreeSem, 1, B_CAN_INTERRUPT, 0);
	if (result != B_OK)
		return result;

	// Writes complete in the order they were queued, so the next buffer is
	// the free one. The lock keeps that order the order of the buffers.
	MutexLocker locker(fWriteLock);

	result = B_OK;
	bool retry = false;
	// checks both for the same reason as Read()
	if (!fTransfersEnabled || fRemoved) {
		result = fRemoved ? B_DEVICE_NOT_FOUND : B_CANCELED;
	} else if (atomic_get(&fWriteState) == kWriteRetrying) {
		// drop the frame, as those queued after the failed one
		result = B_BUSY;
	} else if (atomic_get(&fWriteState) == kWriteFailed) {
		// The frames queued after the failed one are lost, too. Only one is
		// queued until it is known to work again, as in Read().
		gUSBModule->cancel_queued_transfers(fWriteEndpoint);
		result = gUSBModule->clear_feature(fWriteEndpoint,
			USB_FEATURE_ENDPOINT_HALT);
		if (result == B_OK)
			atomic_set(&fWriteState, kWriteRetrying);
		else
			TRACE_ALWAYS("failed to clear halt state on write\n");
		retry = result == B_OK;
	}

	uint8 *data = fWriteBuffers[fWriteNext];
	if (result == B_OK)
		result = copy_data(data, buffer, length);

	if (result == B_OK) {
		// A frame that fills its last packet would leave the device waiting
		// for more. The xhci driver cannot send the empty packet meant for
		// this, but a byte of padding ends the transfer as well.
		size_t transferLength = length;
		if ((length % fWriteMaxPacketSize) == 0)
			data[transferLength++] = 0;

		result = gUSBModule->queue_bulk(fWriteEndpoint, data, transferLength,
			_WriteCallback, this);
	}

	if (result != B_OK) {
		if (retry)
			atomic_set(&fWriteState, kWriteFailed);
		release_sem(fWriteFreeSem);
		return result;
	}

	fWriteNext = (fWriteNext + 1) % fQueueLength;
	*numBytes = length;
	return B_OK;
}


status_t
ECMDevice::Control(uint32 op, void *buffer, size_t length)
{
	switch (op) {
		case ETHER_INIT:
			return B_OK;

		case ETHER_GETADDR:
			memcpy(buffer, &fMACAddress, sizeof(fMACAddress));
			return B_OK;

		case ETHER_GETFRAMESIZE:
			*(uint32 *)buffer = fMaxSegmentSize;
			return B_OK;

		case ETHER_ADDMULTI:
			fReceiveMulticast = true;
			_EnableMulticast();
			return B_OK;

		case ETHER_REMMULTI:
			// The device keeps passing on all multicast packets; the stack
			// drops those nobody asked for.
			return B_OK;

		case ETHER_SET_LINK_STATE_SEM:
			fLinkStateChangeSem = *(sem_id *)buffer;
			return B_OK;

		case ETHER_GET_LINK_STATE:
		{
			// the stack asks for this once a second
			_CheckNotifications();

			ether_link_state *state = (ether_link_state *)buffer;
			state->media = IFM_ETHER | IFM_FULL_DUPLEX
				| (fHasConnection ? IFM_ACTIVE : 0);
			state->quality = 1000;
			state->speed = fDownstreamSpeed;
			return B_OK;
		}

		default:
			// The stack also asks for optional things, like SIOCGIFSTATS on
			// each statistics read: not worth a syslog line each time.
			TRACE("unsupported ioctl %" B_PRIu32 "\n", op);
	}

	return B_DEV_INVALID_IOCTL;
}


void
ECMDevice::Removed()
{
	fRemoved = true;
	fHasConnection = false;
	fDownstreamSpeed = fUpstreamSpeed = 0;

	// the notify hook is different from the read and write hooks as it does
	// itself schedule traffic (while the other hooks only release a semaphore
	// to notify another thread which in turn safely checks for the removed
	// case) - so we must ensure that we are not inside the notify hook anymore
	// before returning, as we would otherwise violate the promise not to use
	// any of the pipes after returning from the removed hook
	while (atomic_add(&fInsideNotify, 0) != 0)
		snooze(100);

	_EnableTransfers(false);

	gUSBModule->cancel_queued_transfers(fNotifyEndpoint);
	gUSBModule->cancel_queued_transfers(fReadEndpoint);
	gUSBModule->cancel_queued_transfers(fWriteEndpoint);

	if (fLinkStateChangeSem >= B_OK)
		release_sem_etc(fLinkStateChangeSem, 1, B_DO_NOT_RESCHEDULE);
}


status_t
ECMDevice::CompareAndReattach(usb_device device)
{
	const usb_device_descriptor *deviceDescriptor
		= gUSBModule->get_device_descriptor(device);

	if (deviceDescriptor == NULL) {
		TRACE_ALWAYS("failed to get device descriptor\n");
		return B_ERROR;
	}

	if (deviceDescriptor->vendor_id != fVendorID
		&& deviceDescriptor->product_id != fProductID) {
		// this certainly isn't the same device
		return B_BAD_VALUE;
	}

	// this might be the same device that was replugged - read the MAC address
	// (which should be at the same index) to make sure
	uint8 macBuffer[6];
	if (_ReadMACAddress(device, macBuffer) != B_OK
		|| memcmp(macBuffer, fMACAddress, sizeof(macBuffer)) != 0) {
		// reading the MAC address failed or they are not the same
		return B_BAD_VALUE;
	}

	// this is the same device that was replugged - clear the removed state,
	// re-setup the endpoints and transfers and open the device if it was
	// previously opened
	fDevice = device;
	fRemoved = false;
	status_t result = _SetupDevice();
	if (result != B_OK) {
		fRemoved = true;
		return result;
	}

	// in case notifications do not work we will have a hardcoded connection
	// need to register that and notify the network stack ourselfs if this is
	// the case as the open will not result in a corresponding notification
	bool noNotifications = fHasConnection;

	if (fOpen) {
		fOpen = false;
		result = Open();
		if (result == B_OK && noNotifications && fLinkStateChangeSem >= B_OK)
			release_sem_etc(fLinkStateChangeSem, 1, B_DO_NOT_RESCHEDULE);
	}

	return B_OK;
}


status_t
ECMDevice::_SetupDevice()
{
	const usb_device_descriptor *deviceDescriptor
                = gUSBModule->get_device_descriptor(fDevice);

	if (deviceDescriptor == NULL) {
		TRACE_ALWAYS("failed to get device descriptor\n");
		return B_ERROR;
	}

	uint8 controlIndex = 0;
	uint8 dataIndex = 0;
	bool foundUnionDescriptor = false;
	bool foundEthernetDescriptor = false;
	bool found = false;
	const usb_configuration_info *config = NULL;
	for (int i = 0; i < deviceDescriptor->num_configurations && !found; i++) {
		config = gUSBModule->get_nth_configuration(fDevice, i);
		if (config == NULL)
			continue;

		for (size_t j = 0; j < config->interface_count && !found; j++) {
			const usb_interface_info *interface = config->interface[j].active;
			usb_interface_descriptor *descriptor = interface->descr;
			if (descriptor->interface_class != USB_CDC_COMMUNICATION_INTERFACE_CLASS
				|| descriptor->interface_subclass != USB_CDC_COMMUNICATION_INTERFACE_ECM_SUBCLASS
				|| interface->generic_count == 0) {
				continue;
			}

			// try to find and interpret the union and ethernet functional
			// descriptors
			foundUnionDescriptor = foundEthernetDescriptor = false;
			for (size_t k = 0; k < interface->generic_count; k++) {
				usb_generic_descriptor *generic = &interface->generic[k]->generic;
				if (generic->length >= 5
					&& generic->data[0] == USB_CDC_UNION_FUNCTIONAL_DESCRIPTOR) {
					controlIndex = generic->data[1];
					dataIndex = generic->data[2];
					foundUnionDescriptor = true;
				} else if (generic->length >= sizeof(usb_cdc_ethernet_functional_descriptor)
					&& generic->data[0] == USB_CDC_ETHERNET_FUNCTIONAL_DESCRIPTOR) {
					usb_cdc_ethernet_functional_descriptor *ethernet
						= (usb_cdc_ethernet_functional_descriptor *)generic;
					fMACAddressIndex = ethernet->mac_address_index;
					fMaxSegmentSize = ethernet->max_segment_size;
					foundEthernetDescriptor = true;
				}

				if (foundUnionDescriptor && foundEthernetDescriptor) {
					found = true;
					break;
				}
			}
		}
	}

	if (!foundUnionDescriptor) {
		TRACE_ALWAYS("did not find a union descriptor\n");
		return B_ERROR;
	}

	if (!foundEthernetDescriptor) {
		TRACE_ALWAYS("did not find an ethernet descriptor\n");
		return B_ERROR;
	}

	// set the current configuration
	gUSBModule->set_configuration(fDevice, config);
	if (controlIndex >= config->interface_count) {
		TRACE_ALWAYS("control interface index invalid\n");
		return B_ERROR;
	}

	// check that the indicated control interface fits our needs
	usb_interface_info *interface = config->interface[controlIndex].active;
	usb_interface_descriptor *descriptor = interface->descr;
	if ((descriptor->interface_class != USB_COMMUNICATION_DEVICE_CLASS
		|| descriptor->interface_subclass != USB_CDC_COMMUNICATION_INTERFACE_ECM_SUBCLASS)
		|| interface->endpoint_count == 0) {
		TRACE_ALWAYS("control interface invalid\n");
		return B_ERROR;
	}

	fControlInterfaceIndex = controlIndex;
	fNotifyEndpoint = interface->endpoint[0].handle;
	fNotifyBufferLength = min_c(interface->endpoint[0].descr->max_packet_size,
		kNotifyBufferSize);

	if (dataIndex >= config->interface_count) {
		TRACE_ALWAYS("data interface index invalid\n");
		return B_ERROR;
	}

	// check that the indicated data interface fits our needs
	if (config->interface[dataIndex].alt_count < 2) {
		TRACE_ALWAYS("data interface does not provide two alternate interfaces\n");
		return B_ERROR;
	}

	// alternate 0 is the disabled, endpoint-less default interface
	interface = &config->interface[dataIndex].alt[1];
	descriptor = interface->descr;
	if (descriptor->interface_class != USB_CDC_DATA_INTERFACE_CLASS
		|| interface->endpoint_count < 2) {
		TRACE_ALWAYS("data interface invalid\n");
		return B_ERROR;
	}

	fDataInterfaceIndex = dataIndex;
	return B_OK;
}


/*!	Restarts the notifications after an error, and gives a device that never
	reports its link one.
*/
void
ECMDevice::_CheckNotifications()
{
	// Removed() waits for this as for the callback
	atomic_add(&fInsideNotify, 1);

	if (fOpen && !fRemoved
		&& atomic_test_and_set(&fNotifyQueued, 1, 0) == 0) {
		// resets the endpoint, should it still be halted
		gUSBModule->cancel_queued_transfers(fNotifyEndpoint);
		if (gUSBModule->clear_feature(fNotifyEndpoint,
				USB_FEATURE_ENDPOINT_HALT) != B_OK)
			TRACE_ALWAYS("failed to clear the halt of the notifications\n");

		if (gUSBModule->queue_interrupt(fNotifyEndpoint, fNotifyBuffer,
				fNotifyBufferLength, _NotifyCallback, this) != B_OK)
			atomic_set(&fNotifyQueued, 0);
	}

	if (fOpen && !fRemoved && !fHasConnection && !fLinkReported
		&& system_time() - fOpenTime > kLinkReportTimeout) {
		fDownstreamSpeed = fUpstreamSpeed = 1000 * 1000 * 10; // 10Mbps
		fHasConnection = true;
	}

	atomic_add(&fInsideNotify, -1);
}


void
ECMDevice::_EnableMulticast()
{
	// Removed() waits for this as for the callback
	atomic_add(&fInsideNotify, 1);

	const usb_configuration_info *config
		= fRemoved ? NULL : gUSBModule->get_configuration(fDevice);
	if (config == NULL) {
		atomic_add(&fInsideNotify, -1);
		return;
	}

	uint8 interface = config->interface[fControlInterfaceIndex].active->descr
		->interface_number;

	// The request is optional. A device without it has no filter to change, so
	// a failure is no reason to refuse the multicast group.
	status_t result = gUSBModule->send_request(fDevice,
		USB_REQTYPE_CLASS | USB_REQTYPE_INTERFACE_OUT,
		USB_CDC_SET_ETHERNET_PACKET_FILTER,
		ECM_FILTER_DIRECTED | ECM_FILTER_BROADCAST | ECM_FILTER_ALL_MULTICAST,
		interface, 0, NULL, NULL);
	if (result != B_OK) {
		TRACE_ALWAYS("setting the packet filter failed: %s\n",
			strerror(result));
	}

	atomic_add(&fInsideNotify, -1);
}


status_t
ECMDevice::_ReadMACAddress(usb_device device, uint8 *buffer)
{
	if (fMACAddressIndex == 0)
		return B_BAD_VALUE;

	size_t actualLength = 0;
	size_t macStringLength = 26;
	uint8 macString[macStringLength];
	uint8 langid[4];

	status_t result = gUSBModule->get_descriptor(device, USB_DESCRIPTOR_STRING,
		0, 0, langid, sizeof(langid), &actualLength);
	if (result != B_OK)
		return result;

	result = gUSBModule->get_descriptor(device, USB_DESCRIPTOR_STRING,
		fMACAddressIndex, ((langid[3] << 8) | langid[2]),
		macString, macStringLength, &actualLength);
	if (result != B_OK)
		return result;

	if (actualLength != macStringLength) {
		TRACE_ALWAYS("did not retrieve full mac address\n");
		return B_ERROR;
	}

	char macPart[3];
	macPart[2] = 0;
	for (int32 i = 0; i < 6; i++) {
		macPart[0] = macString[2 + i * 4 + 0];
		macPart[1] = macString[2 + i * 4 + 2];
		buffer[i] = strtol(macPart, NULL, 16);
	}

	TRACE_ALWAYS("read mac address: %02x:%02x:%02x:%02x:%02x:%02x\n",
		buffer[0], buffer[1], buffer[2], buffer[3], buffer[4], buffer[5]);
	return B_OK;
}


status_t
ECMDevice::_AllocateBuffers()
{
	// leave room for the padding, and only use full packets
	fBufferSize = ROUNDUP((size_t)fMaxSegmentSize + 1, 2048);

	for (int32 i = 0; i < fQueueLength; i++) {
		fReadSlots[i].device = this;
		fReadSlots[i].buffer = (uint8 *)malloc(fBufferSize);
		fWriteBuffers[i] = (uint8 *)malloc(fBufferSize);
		if (fReadSlots[i].buffer == NULL || fWriteBuffers[i] == NULL)
			return B_NO_MEMORY;
	}

	return B_OK;
}


bool
ECMDevice::_IsOnXHCI()
{
	// The name of a device starts with the index of its bus. Only the root hubs
	// of xhci report USB 3.
	char name[64];
	memset(name, 0, sizeof(name));
	memcpy(name, &fDevice, sizeof(fDevice));
	if (gUSBModule->usb_ioctl('DNAM', name, sizeof(name) - 1) != B_OK)
		return false;

	usb_device rootHub;
	if (gUSBModule->get_nth_roothub(strtoul(name, NULL, 10), &rootHub) != B_OK)
		return false;

	const usb_device_descriptor *descriptor
		= gUSBModule->get_device_descriptor(rootHub);
	return descriptor != NULL && descriptor->usb_version >= 0x0300;
}


void
ECMDevice::_EnableTransfers(bool enable)
{
	MutexLocker readLocker(fReadLock);
	MutexLocker writeLocker(fWriteLock);
	// Removed() may come in while Open() is still running
	fTransfersEnabled = enable && !fRemoved;
	if (fTransfersEnabled) {
		// Open() has replaced the pipes
		fReadRetry = false;
		atomic_set(&fWriteState, kWriteReady);
	}

	// Frames nobody has taken yet must not show up after the next Open().
	if (!fTransfersEnabled) {
		for (int32 i = 0; i < fReadsQueued; i++)
			fReadSlots[(fReadHead + i) % fQueueLength].stale = true;
	}
}


/*!	Queues all reads that are not queued yet. Fails only if there is none to
	wait for.
*/
status_t
ECMDevice::_QueueReads()
{
	MutexLocker locker(fReadLock);

	if (!fTransfersEnabled)
		return fRemoved ? B_DEVICE_NOT_FOUND : B_CANCELED;

	while (fReadsQueued < (fReadRetry ? 1 : fQueueLength)) {
		read_slot &slot
			= fReadSlots[(fReadHead + fReadsQueued) % fQueueLength];
		slot.stale = false;
		slot.retry = fReadRetry;
		atomic_set(&slot.status, B_BUSY);
		status_t result = gUSBModule->queue_bulk(fReadEndpoint, slot.buffer,
			fBufferSize, _ReadCallback, &slot);
		if (result != B_OK)
			return fReadsQueued > 0 ? B_OK : result;

		fReadsQueued++;
	}

	return B_OK;
}


void
ECMDevice::_ReadCallback(void *cookie, int32 status, void *data,
	size_t actualLength)
{
	read_slot *slot = (read_slot *)cookie;
	slot->length = actualLength;
	atomic_set(&slot->status, status);
	release_sem_etc(slot->device->fReadDoneSem, 1, B_DO_NOT_RESCHEDULE);
}


void
ECMDevice::_WriteCallback(void *cookie, int32 status, void *data,
	size_t actualLength)
{
	ECMDevice *device = (ECMDevice *)cookie;
	if (status == B_OK) {
		atomic_test_and_set(&device->fWriteState, kWriteReady, kWriteRetrying);
	} else if (status == B_CANCELED) {
		atomic_test_and_set(&device->fWriteState, kWriteFailed, kWriteRetrying);
	} else if (!device->fRemoved) {
		// no request can be sent from here, the next Write() clears the halt
		TRACE_ALWAYS("write error: %s\n", strerror(status));
		atomic_set(&device->fWriteState, kWriteFailed);
	}
	release_sem_etc(device->fWriteFreeSem, 1, B_DO_NOT_RESCHEDULE);
}


void
ECMDevice::_NotifyCallback(void *cookie, int32 status, void *data,
	size_t actualLength)
{
	ECMDevice *device = (ECMDevice *)cookie;
	atomic_add(&device->fInsideNotify, 1);
	if (status == B_CANCELED || device->fRemoved || !device->fOpen) {
		atomic_add(&device->fInsideNotify, -1);
		atomic_set(&device->fNotifyQueued, 0);
		return;
	}

	if (status == B_OK && actualLength >= sizeof(cdc_notification)) {
		bool linkStateChange = false;
		cdc_notification *notification
			= (cdc_notification *)device->fNotifyBuffer;

		switch (notification->notification_code) {
			case CDC_NOTIFY_NETWORK_CONNECTION:
			{
				TRACE("connection state change to %d\n", notification->value);
				bool hasConnection = notification->value > 0;
				linkStateChange = hasConnection != device->fHasConnection;
				device->fHasConnection = hasConnection;
				device->fConnectionNotified = true;
				device->fLinkReported = true;
				break;
			}

			case CDC_NOTIFY_CONNECTION_SPEED_CHANGE:
			{
				if (notification->data_length < sizeof(cdc_connection_speed)
					|| actualLength < sizeof(cdc_notification)
					+ sizeof(cdc_connection_speed)) {
					TRACE_ALWAYS("not enough data in connection speed change\n");
					break;
				}

				cdc_connection_speed *speed;
				speed = (cdc_connection_speed *)&notification->data[0];
				linkStateChange
					= speed->upstream_speed != device->fUpstreamSpeed
						|| speed->downstream_speed != device->fDownstreamSpeed;
				device->fUpstreamSpeed = speed->upstream_speed;
				device->fDownstreamSpeed = speed->downstream_speed;
				device->fLinkReported = true;
				// The link state comes from NetworkConnection; only a device
				// that never reports its connection gets it from the speed.
				if (!device->fConnectionNotified) {
					bool hasConnection = speed->downstream_speed > 0;
					if (hasConnection != device->fHasConnection)
						linkStateChange = true;
					device->fHasConnection = hasConnection;
				}
				TRACE("connection speed change to %" B_PRIu32 "/%" B_PRIu32
					"\n",
					speed->downstream_speed, speed->upstream_speed);
				break;
			}

			default:
				TRACE_ALWAYS("unsupported notification 0x%02x\n",
					notification->notification_code);
				break;
		}

		// Realtek adapters repeat both notifications about twice a second:
		// only a change is worth waking the stack's link checker for.
		if (linkStateChange && device->fLinkStateChangeSem >= B_OK)
			release_sem_etc(device->fLinkStateChangeSem, 1, B_DO_NOT_RESCHEDULE);
	}

	if (status != B_OK)
		TRACE_ALWAYS("notification error: %s\n", strerror(status));

	// Schedule the next notification buffer. After an error the halt has to be
	// cleared first, but that request would wait for the thread that runs this
	// callback: leave it to _CheckNotifications().
	const bool queued = status == B_OK
		&& gUSBModule->queue_interrupt(device->fNotifyEndpoint,
			device->fNotifyBuffer, device->fNotifyBufferLength, _NotifyCallback,
			device) == B_OK;

	// WaitForCallbacks() waits for these two, in this order
	atomic_add(&device->fInsideNotify, -1);
	if (!queued)
		atomic_set(&device->fNotifyQueued, 0);
}
