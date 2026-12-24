/*
 * Copyright 2026, air/OS. All rights reserved.
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	The Raspberry Pi 4's Bluetooth: a Broadcom BCM4345C0 behind the mini
	UART, speaking HCI with H4 framing (a type byte in front of every
	packet).

	The device is set up when it is opened: the controller is reset, and then
	registered with the HCI layer, which gets every complete packet without
	its type byte. Voice (SCO) packets have nowhere to go in this stack and
	are dropped.

	The controller is powered by the firmware's BT_ON line (line 0 of the
	GPIO expander behind the VideoCore mailbox); the UEFI firmware leaves it
	on. It is only switched on here if the controller does not answer.
*/


#include <string.h>

#include <Drivers.h>
#include <KernelExport.h>
#include <kernel.h>
#include <lock.h>
#include <net_buffer.h>
#include <util/AutoLock.h>

#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_transport.h>

#include <bcm2711_mailbox.h>

#include "h4bcm.h"
#include "mini_uart.h"
#include "patchram.h"


#define DEVICE_PATH			"bluetooth/h4/h4bcm/0"

#define H4_COMMAND			0x01
#define H4_ACL				0x02
#define H4_SCO				0x03
#define H4_EVENT			0x04

#define HCI_RESET					0x0c03
#define HCI_READ_LOCAL_VERSION		0x1001
#define HCI_READ_BD_ADDR			0x1009
#define HCI_BCM_WRITE_BD_ADDR		0xfc01
#define HCI_EVENT_COMMAND_COMPLETE	0x0e

// VideoCore firmware property tags
#define TAG_GET_BOARD_MAC	0x00010003
#define TAG_GET_CLOCK_RATE	0x00030002
#define  CLOCK_CORE			4		// the mini UART's clock
#define TAG_GET_GPIO_STATE	0x00030041
#define TAG_SET_GPIO_STATE	0x00038041
#define GPIO_BT_ON			128		// the expander's first line

static const bigtime_t kCommandTimeout = 2000000;


int32 api_version = B_CUR_DRIVER_API_VERSION;

static bt_hci_module_info* sHci;
static net_buffer_module_info* sBuffers;
static bcm2711_mailbox_module_info* sMailbox;
static mini_uart_resources sResources;

static const char* sDeviceNames[] = { DEVICE_PATH, NULL };

static mutex sLock = MUTEX_INITIALIZER("h4bcm");
static mutex sSendLock = MUTEX_INITIALIZER("h4bcm send");
static bool sOpen;
static bool sUartOpen;
static int32 sReady;			// set up; packets go up to the HCI layer
static hci_id sHciId = -1;
static bt_hci_statistics sStatistics;
static uint8 sSendBuffer[1 + HCI_MAX_FRAME_SIZE];

// the receiving side's state: the packet being put together
static uint8 sPacket[HCI_MAX_FRAME_SIZE];
static uint8 sType;
static size_t sHave;
static size_t sHeaderSize;
static size_t sWanted;

// the last event while the controller is being set up
static mutex sSetupLock = MUTEX_INITIALIZER("h4bcm setup");
static sem_id sSetupSem = -1;
static uint8 sSetupEvent[HCI_MAX_EVENT_SIZE];
static size_t sSetupEventSize;


//	#pragma mark - receiving


/*!	One complete packet without its type byte. */
static void
deliver(uint8 type, uint8* data, size_t length)
{
	sStatistics.successfulRX++;
	if (type == H4_EVENT) {
		if (atomic_get(&sReady) == 0) {
			// for h4bcm_command()
			MutexLocker locker(sSetupLock);
			memcpy(sSetupEvent, data, length);
			sSetupEventSize = length;
			locker.Unlock();
			release_sem(sSetupSem);
			return;
		}
		sHci->PostTransportPacket(sHciId, BT_EVENT, data, length);
	} else if (type == H4_ACL) {
		if (atomic_get(&sReady) != 0)
			sHci->PostTransportPacket(sHciId, BT_ACL, data, length);
	}
}


/*!	Cuts the bytes from the UART into packets. A packet that stops coming
	for 100 ms (\a data is NULL) is dropped, so that a byte lost or
	garbage at power-up cannot leave the framing out of step for good.
*/
static void
receive(const uint8* data, size_t length)
{
	if (data == NULL) {
		if (sType != 0) {
			sStatistics.errorRX++;
			sType = 0;
		}
		return;
	}

	for (size_t i = 0; i < length; i++) {
		uint8 byte = data[i];
		sStatistics.bytesRX++;

		if (sType == 0) {
			// between packets: a type byte
			if (byte == H4_EVENT)
				sHeaderSize = 2;
			else if (byte == H4_ACL)
				sHeaderSize = 4;
			else if (byte == H4_SCO)
				sHeaderSize = 3;
			else {
				// out of step; the next known type byte ends it
				sStatistics.errorRX++;
				continue;
			}
			sType = byte;
			sHave = 0;
			sWanted = sHeaderSize;
			continue;
		}

		if (sHave < sizeof(sPacket))
			sPacket[sHave] = byte;
		sHave++;

		if (sHave == sHeaderSize) {
			size_t payload;
			if (sType == H4_EVENT)
				payload = sPacket[1];
			else if (sType == H4_ACL)
				payload = sPacket[2] | (sPacket[3] << 8);
			else
				payload = sPacket[2];
			sWanted = sHeaderSize + payload;
		}

		if (sHave == sWanted) {
			if (sWanted <= sizeof(sPacket) && sType != H4_SCO)
				deliver(sType, sPacket, sWanted);
			else if (sType != H4_SCO)
				sStatistics.errorRX++;
			sType = 0;
		}
	}
}


//	#pragma mark - sending


static status_t
send_packet_locked(uint8 type, const uint8* data, size_t length)
{
	ASSERT_LOCKED_MUTEX(&sSendLock);
	if (length > HCI_MAX_FRAME_SIZE)
		return B_BAD_VALUE;

	sSendBuffer[0] = type;
	if (data != sSendBuffer + 1)
		memcpy(sSendBuffer + 1, data, length);
	status_t status = mini_uart_send(sSendBuffer, length + 1);
	if (status != B_OK) {
		sStatistics.errorTX++;
		return status;
	}
	sStatistics.bytesTX += length + 1;
	sStatistics.successfulTX++;
	return B_OK;
}


static status_t
send_packet(uint8 type, const uint8* data, size_t length)
{
	MutexLocker locker(sSendLock);
	return send_packet_locked(type, data, length);
}


/*!	The HCI layer's hook. Commands stay the caller's; data is the
	transport's to free, sent or not.
*/
static status_t
send_buffer(hci_id id, net_buffer* buffer)
{
	status_t status = B_DEV_NOT_READY;
	if (id == sHciId && atomic_get(&sReady) != 0) {
		MutexLocker locker(sSendLock);
		size_t size = buffer->size;
		status = B_BAD_VALUE;
		if (size <= HCI_MAX_FRAME_SIZE
			&& sBuffers->read(buffer, 0, sSendBuffer + 1, size) == B_OK) {
			if (buffer->protocol == BT_COMMAND)
				status = send_packet_locked(H4_COMMAND, sSendBuffer + 1, size);
			else if (buffer->protocol == BT_ACL)
				status = send_packet_locked(H4_ACL, sSendBuffer + 1, size);
			else
				status = B_NOT_SUPPORTED;
		}
	}

	if (buffer->protocol == BT_ACL)
		sBuffers->free(buffer);
	return status;
}


static bt_hci_transport_hooks sHooks = {
	&send_buffer,
	&send_buffer,
	&send_buffer,
	NULL,
	NULL,
	H4
};


//	#pragma mark - setting up the controller


status_t
h4bcm_command(uint16 opcode, const void* parameters, uint8 length,
	bigtime_t timeout, uint8* reply, size_t* _replyLength)
{
	uint8 command[3 + 255];
	command[0] = opcode & 0xff;
	command[1] = opcode >> 8;
	command[2] = length;
	if (length > 0)
		memcpy(command + 3, parameters, length);

	// nothing left over from before
	while (acquire_sem_etc(sSetupSem, 1, B_RELATIVE_TIMEOUT, 0) == B_OK)
		;

	status_t status = send_packet(H4_COMMAND, command, 3 + length);
	if (status != B_OK)
		return status;

	bigtime_t end = system_time() + timeout;
	while (true) {
		bigtime_t left = end - system_time();
		if (left <= 0 || acquire_sem_etc(sSetupSem, 1, B_RELATIVE_TIMEOUT,
				left) != B_OK) {
			return B_TIMED_OUT;
		}

		// event code, length, packets allowed, opcode, status, parameters
		MutexLocker locker(sSetupLock);
		if (sSetupEventSize < 6 || sSetupEvent[0] != HCI_EVENT_COMMAND_COMPLETE
			|| (sSetupEvent[3] | (sSetupEvent[4] << 8)) != opcode) {
			continue;
		}
		if (reply != NULL && _replyLength != NULL) {
			size_t size = min_c(*_replyLength, sSetupEventSize - 6);
			memcpy(reply, sSetupEvent + 6, size);
			*_replyLength = size;
		}
		return sSetupEvent[5] == 0 ? B_OK : B_IO_ERROR;
	}
}


static status_t
mailbox_property(uint32 tag, uint32 first, uint32* second)
{
	uint32 values[2] = { first, *second };
	status_t status = sMailbox->property(tag, values, 2);
	if (status == B_OK)
		*second = values[1];
	return status;
}


static void
log_address(const char* what, const uint8* address)
{
	// BD_ADDR goes low byte first
	INFO("%s %02x:%02x:%02x:%02x:%02x:%02x\n", what, address[5], address[4],
		address[3], address[2], address[1], address[0]);
}


/*!	Gives the controller an address of its own if it has its ROM's
	(aa:aa:aa:aa:aa:aa on the BCM4345C0: every unpatched controller has it).
	The patched controller takes its address from its OTP memory, and that
	is the board's MAC address (the Ethernet one, from the firmware) + 2,
	Wi-Fi's being + 1. The same is given to an unpatched one.
*/
static void
check_address()
{
	uint8 address[6];
	size_t length = sizeof(address);
	if (h4bcm_command(HCI_READ_BD_ADDR, NULL, 0, kCommandTimeout, address,
			&length) != B_OK || length != sizeof(address)) {
		return;
	}

	static const uint8 kDefault[6] = { 0xaa, 0xaa, 0xaa, 0xaa, 0xaa, 0xaa };
	if (memcmp(address, kDefault, sizeof(address)) != 0) {
		log_address("address", address);
		return;
	}

	uint32 values[2] = {};
	if (sMailbox->property(TAG_GET_BOARD_MAC, values, 2) != B_OK) {
		INFO("the controller has its default address, and the board's MAC "
			"address is unknown\n");
		return;
	}
	const uint8* mac = (const uint8*)values;
	uint32 nic = ((mac[3] << 16) | (mac[4] << 8) | mac[5]) + 2;
	address[0] = nic & 0xff;
	address[1] = (nic >> 8) & 0xff;
	address[2] = (nic >> 16) & 0xff;
	address[3] = mac[2];
	address[4] = mac[1];
	address[5] = mac[0];
	uint8 written[6];
	length = sizeof(written);
	if (h4bcm_command(HCI_BCM_WRITE_BD_ADDR, address, sizeof(address),
			kCommandTimeout) == B_OK
		&& h4bcm_command(HCI_READ_BD_ADDR, NULL, 0, kCommandTimeout, written,
			&length) == B_OK && length == sizeof(written)
		&& memcmp(written, address, sizeof(address)) == 0) {
		log_address("default address replaced by the board's:", address);
	} else
		log_address("the controller did not take the address", address);
}


/*!	Resets the controller, switching it on first if it does not answer. */
static status_t
reset_controller()
{
	uint32 power = 0;
	status_t powerStatus = mailbox_property(TAG_GET_GPIO_STATE, GPIO_BT_ON,
		&power);
	if (powerStatus == B_OK)
		INFO("BT_ON is %s\n", power != 0 ? "on" : "off");
	else
		INFO("BT_ON state unknown: %s\n", strerror(powerStatus));

	status_t status = h4bcm_command(HCI_RESET, NULL, 0, kCommandTimeout);
	if (status != B_TIMED_OUT || (powerStatus == B_OK && power != 0))
		return status;

	// the controller should start at its default speed, the UART's
	uint32 on = 1;
	status = mailbox_property(TAG_SET_GPIO_STATE, GPIO_BT_ON, &on);
	INFO("switching BT_ON on: %s\n", strerror(status));
	snooze(200000);
	return h4bcm_command(HCI_RESET, NULL, 0, kCommandTimeout);
}


static status_t
setup_controller()
{
	status_t status = reset_controller();
	if (status != B_OK) {
		ERROR("the controller does not answer a reset: %s\n",
			strerror(status));
		mini_uart_dump_state();
		return status;
	}

	// HCI version, revision, LMP version, manufacturer, LMP subversion
	uint8 version[8];
	size_t length = sizeof(version);
	status = h4bcm_command(HCI_READ_LOCAL_VERSION, NULL, 0, kCommandTimeout,
		version, &length);
	if (status == B_OK && length == sizeof(version)) {
		INFO("HCI %u revision %#x, LMP %u subversion %#x, manufacturer %u\n",
			version[0], version[1] | (version[2] << 8), version[3],
			version[6] | (version[7] << 8), version[4] | (version[5] << 8));
	}

	status = bcm_patch_controller(&h4bcm_command, "h4bcm");
	if (status != B_OK)
		return status;

	check_address();
	return B_OK;
}


//	#pragma mark - device


static void
take_down()
{
	if (sHciId >= 0) {
		atomic_set(&sReady, 0);
		sHci->UnregisterDriver(sHciId);
		sHciId = -1;
	}

	if (sUartOpen) {
		// whatever the controller was doing stops (scanning, links)
		h4bcm_command(HCI_RESET, NULL, 0, 500000);
		sUartOpen = false;
	}
	mini_uart_close();

	if (sSetupSem >= 0)
		delete_sem(sSetupSem);
	sSetupSem = -1;
}


static status_t
bring_up()
{
	sSetupSem = create_sem(0, "h4bcm setup");
	if (sSetupSem < 0)
		return sSetupSem;

	atomic_set(&sReady, 0);
	sType = 0;
	memset(&sStatistics, 0, sizeof(sStatistics));

	uint32 clock = 0;
	status_t status = mailbox_property(TAG_GET_CLOCK_RATE, CLOCK_CORE,
		&clock);
	if (status != B_OK || clock == 0) {
		ERROR("no core clock rate from the firmware: %s\n", strerror(status));
		return status != B_OK ? status : B_ERROR;
	}

	status = mini_uart_open(&sResources, clock, receive);
	if (status != B_OK)
		return status;
	sUartOpen = true;

	status = setup_controller();
	if (status != B_OK)
		return status;

	bluetooth_device* device;
	status = sHci->RegisterDriver(&sHooks, &device);
	if (status != B_OK)
		return status;
	sHciId = device->index;
	atomic_set(&sReady, 1);
	return B_OK;
}


static status_t
h4_open(const char* name, uint32 flags, void** _cookie)
{
	MutexLocker locker(sLock);
	if (sOpen)
		return B_BUSY;

	status_t status = bring_up();
	if (status != B_OK) {
		take_down();
		return status;
	}

	sOpen = true;
	*_cookie = NULL;
	return B_OK;
}


static status_t
h4_close(void* cookie)
{
	return B_OK;
}


static status_t
h4_free(void* cookie)
{
	MutexLocker locker(sLock);
	take_down();
	sOpen = false;
	return B_OK;
}


static status_t
h4_control(void* cookie, uint32 op, void* buffer, size_t length)
{
	if (buffer == NULL || !IS_USER_ADDRESS(buffer))
		return B_BAD_VALUE;

	switch (op) {
		case ISSUE_BT_COMMAND:
		{
			// opcode, length, parameters; no type byte
			uint8 command[3 + 255];
			if (length < 3 || length > sizeof(command))
				return B_BAD_VALUE;
			if (user_memcpy(command, buffer, length) != B_OK)
				return B_BAD_ADDRESS;
			// the controller would wait for what the header promises
			if (command[2] != length - 3)
				return B_BAD_VALUE;
			if (atomic_get(&sReady) == 0)
				return B_DEV_NOT_READY;
			return send_packet(H4_COMMAND, command, length);
		}

		case BT_UP:
			// receiving since the device was opened
			return atomic_get(&sReady) != 0 ? B_OK : B_DEV_NOT_READY;

		case GET_STATS:
			return user_memcpy(buffer, &sStatistics, sizeof(sStatistics));

		case GET_HCI_ID:
			return user_memcpy(buffer, &sHciId, sizeof(hci_id));
	}

	return B_DEV_INVALID_IOCTL;
}


static status_t
h4_read(void* cookie, off_t position, void* buffer, size_t* _length)
{
	*_length = 0;
	return B_OK;
}


static status_t
h4_write(void* cookie, off_t position, const void* buffer, size_t* _length)
{
	*_length = 0;
	return B_NOT_ALLOWED;
}


static device_hooks sDeviceHooks = {
	h4_open,
	h4_close,
	h4_free,
	h4_control,
	h4_read,
	h4_write
};


//	#pragma mark - driver


status_t
init_hardware()
{
	mini_uart_resources resources;
	return mini_uart_find(&resources);
}


status_t
init_driver()
{
	status_t status = mini_uart_find(&sResources);
	if (status != B_OK)
		return status;

	status = get_module(BT_HCI_MODULE_NAME, (module_info**)&sHci);
	if (status != B_OK)
		return status;
	status = get_module(NET_BUFFER_MODULE_NAME, (module_info**)&sBuffers);
	if (status != B_OK) {
		put_module(BT_HCI_MODULE_NAME);
		return status;
	}
	status = get_module(BCM2711_MAILBOX_MODULE_NAME, (module_info**)&sMailbox);
	if (status != B_OK) {
		put_module(NET_BUFFER_MODULE_NAME);
		put_module(BT_HCI_MODULE_NAME);
		return status;
	}
	return B_OK;
}


void
uninit_driver()
{
	put_module(BCM2711_MAILBOX_MODULE_NAME);
	put_module(NET_BUFFER_MODULE_NAME);
	put_module(BT_HCI_MODULE_NAME);
}


const char**
publish_devices()
{
	return sDeviceNames;
}


device_hooks*
find_device(const char* name)
{
	return &sDeviceHooks;
}
