/*
 * Copyright 2026, Haiku, Inc. All rights reserved.
 * Copyright 2026, The RenkuOS authors.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */


// Firmware loader for Realtek Bluetooth controllers. After power-on these
// controllers run their ROM code; the host sends a patch for the ROM
// version in vendor download commands, then resets the controller. The
// patch is kept in RAM: it has to be sent again after every power loss.
// The protocol follows FreeBSD's rtlbtfw (see rtlbt_firmware.cpp, which
// parses the patch file); receiving events, sending commands and reading the
// files are adapted from h2intel.cpp.


#include "h2realtek.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <ByteOrder.h>
#include <FindDirectory.h>
#include <KernelExport.h>
#include <StorageDefs.h>

#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_event.h>
#include <lock.h>

#include "h2debug.h"
#include "rtlbt_firmware.h"


#define REALTEK_OP_READ_LOCAL_VERSION	0x1001
#define REALTEK_OP_RESET				0x0c03
#define REALTEK_OP_DOWNLOAD				0xfc20
#define REALTEK_OP_READ_REGISTER		0xfc61
#define REALTEK_OP_READ_ROM_VERSION		0xfc6d

#define REALTEK_MANUFACTURER			0x005d
// The address Linux's btrtl driver reads. FreeBSD's rtlbt_hw.h has 0xb0000da4
// (RTLBT_SEC_PROJ) instead, one digit apart.
#define REALTEK_KEY_ID_REGISTER			0xb000ada4

#define MAX_FIRMWARE_SIZE				(2 * 1024 * 1024)
#define EVENT_BUFFER_SIZE				1024
#define MAX_RX_ERRORS					10

static const bigtime_t kCommandTimeout = 2000000;


// A controller this loader knows, and what its ROM code reports.
struct realtek_chip {
	uint16		vendor_id;
	uint16		product_id;
	uint16		lmp_subversion;
	uint16		hci_revision;
	uint8		hci_version;
	int32		project_id;		// in the patch file
	const char*	firmware;
	const char*	config;			// optional
};

static const realtek_chip kRealtekChips[] = {
	// RTL8852BU, the Bluetooth part of the RTL8852BE Wi-Fi combo
	{ 0x0bda, 0xb853, 0x8852, 0x000b, 0x0b, 20, "rtl8852bu_fw.bin",
		"rtl8852bu_config.bin" },
};


struct realtek_version {
	uint8	status;
	uint8	hci_version;
	uint16	hci_revision;
	uint8	lmp_version;
	uint16	manufacturer;
	uint16	lmp_subversion;
} _PACKED;


struct realtek_loader {
	bt_usb_dev*			bdev;
	const realtek_chip*	chip;

	// Events come from the interrupt endpoint in packets of its maximum
	// packet size; they are put together here.
	mutex				lock;
	sem_id				eventSem;
	uint8				events[EVENT_BUFFER_SIZE];
	size_t				eventBytes;

	uint8*				rxBuffer;
	size_t				rxSize;
	int32				rxErrors;
	int32				pendingRx;
	bool				stopping;

	uint8				command[3 + 255];
};


static void rx_complete(void* cookie, status_t status, void* data,
	size_t actualLength);


static status_t
queue_rx(realtek_loader* loader)
{
	return usb->queue_interrupt(loader->bdev->intr_in_ep->handle,
		loader->rxBuffer, loader->rxSize, rx_complete, loader);
}


static void
rx_complete(void* cookie, status_t status, void* data, size_t actualLength)
{
	realtek_loader* loader = (realtek_loader*)cookie;

	if (status == B_OK && actualLength > 0) {
		loader->rxErrors = 0;

		mutex_lock(&loader->lock);
		if (loader->eventBytes + actualLength <= EVENT_BUFFER_SIZE) {
			memcpy(loader->events + loader->eventBytes, data, actualLength);
			loader->eventBytes += actualLength;
		} else
			ERROR("realtek: event buffer full, %" B_PRIuSIZE " bytes lost\n",
				actualLength);
		mutex_unlock(&loader->lock);

		release_sem_etc(loader->eventSem, 1, B_DO_NOT_RESCHEDULE);
	} else if (status != B_OK && status != B_CANCELED)
		loader->rxErrors++;

	if (status != B_CANCELED && !loader->stopping
		&& loader->rxErrors < MAX_RX_ERRORS && queue_rx(loader) == B_OK) {
		return;
	}

	atomic_add(&loader->pendingRx, -1);
}


static status_t
start_rx(realtek_loader* loader)
{
	loader->rxSize = max_c(HCI_MAX_EVENT_SIZE,
		loader->bdev->max_packet_size_intr_in);
	loader->rxBuffer = (uint8*)malloc(loader->rxSize);
	if (loader->rxBuffer == NULL)
		return B_NO_MEMORY;

	atomic_add(&loader->pendingRx, 1);
	status_t status = queue_rx(loader);
	if (status != B_OK)
		atomic_add(&loader->pendingRx, -1);
	return status;
}


static void
stop_rx(realtek_loader* loader)
{
	loader->stopping = true;
	usb->cancel_queued_transfers(loader->bdev->intr_in_ep->handle);

	for (int i = 0; i < 100 && atomic_get(&loader->pendingRx) > 0; i++)
		snooze(10000);

	if (atomic_get(&loader->pendingRx) > 0) {
		ERROR("realtek: receive transfer did not stop\n");
		return;
	}

	free(loader->rxBuffer);
	loader->rxBuffer = NULL;
}


// Takes the next complete event out of the received bytes, waiting for it
// until \a deadline.
static status_t
next_event(realtek_loader* loader, uint8* event, size_t* length,
	bigtime_t deadline)
{
	while (true) {
		mutex_lock(&loader->lock);
		if (loader->eventBytes >= 2
			&& loader->eventBytes >= 2 + (size_t)loader->events[1]) {
			*length = 2 + loader->events[1];
			memcpy(event, loader->events, *length);
			loader->eventBytes -= *length;
			memmove(loader->events, loader->events + *length,
				loader->eventBytes);
			mutex_unlock(&loader->lock);
			return B_OK;
		}
		mutex_unlock(&loader->lock);

		status_t status = acquire_sem_etc(loader->eventSem, 1,
			B_ABSOLUTE_TIMEOUT, deadline);
		if (status != B_OK)
			return status;
	}
}


// Sends a command on the control endpoint and waits for its Command
// Complete event. The first return parameter is a status.
static status_t
realtek_command(realtek_loader* loader, uint16 opcode, const void* params,
	uint8 length, void* reply = NULL, size_t replySize = 0,
	size_t* replyLength = NULL)
{
	bt_usb_dev* bdev = loader->bdev;
	loader->command[0] = opcode & 0xff;
	loader->command[1] = opcode >> 8;
	loader->command[2] = length;
	if (length > 0)
		memcpy(loader->command + 3, params, length);

	size_t actualLength;
	status_t status = usb->send_request(bdev->dev, bdev->ctrl_req, 0, 0, 0,
		3 + length, loader->command, &actualLength);
	if (status != B_OK) {
		ERROR("realtek: cannot send command 0x%04x: %s\n", opcode,
			strerror(status));
		return status;
	}

	bigtime_t deadline = system_time() + kCommandTimeout;
	uint8 event[HCI_MAX_EVENT_SIZE];
	size_t eventLength;

	while (true) {
		status = next_event(loader, event, &eventLength, deadline);
		if (status != B_OK) {
			ERROR("realtek: no reply to command 0x%04x: %s\n", opcode,
				strerror(status));
			return status;
		}

		if (event[0] == HCI_EVENT_CMD_COMPLETE && eventLength >= 6
			&& (event[3] | (event[4] << 8)) == opcode) {
			if (event[5] != 0) {
				ERROR("realtek: command 0x%04x failed, status 0x%02x\n",
					opcode, event[5]);
				return B_IO_ERROR;
			}

			size_t copyLength = min_c(eventLength - 5, replySize);
			if (reply != NULL)
				memcpy(reply, event + 5, copyLength);
			if (replyLength != NULL)
				*replyLength = eventLength - 5;
			return B_OK;
		}

		if (event[0] == HCI_EVENT_CMD_STATUS && eventLength >= 6
			&& (event[4] | (event[5] << 8)) == opcode && event[2] != 0) {
			ERROR("realtek: command 0x%04x rejected, status 0x%02x\n",
				opcode, event[2]);
			return B_IO_ERROR;
		}
	}
}


static status_t
read_local_version(realtek_loader* loader, uint16* _lmpSubversion,
	uint16* _hciRevision, uint8* _hciVersion, uint16* _manufacturer)
{
	realtek_version version;
	size_t length;
	status_t status = realtek_command(loader, REALTEK_OP_READ_LOCAL_VERSION,
		NULL, 0, &version, sizeof(version), &length);
	if (status != B_OK)
		return status;
	if (length != sizeof(version)) {
		ERROR("realtek: version reply has %" B_PRIuSIZE " bytes\n", length);
		return B_BAD_DATA;
	}

	*_lmpSubversion = B_LENDIAN_TO_HOST_INT16(version.lmp_subversion);
	*_hciRevision = B_LENDIAN_TO_HOST_INT16(version.hci_revision);
	*_hciVersion = version.hci_version;
	*_manufacturer = B_LENDIAN_TO_HOST_INT16(version.manufacturer);
	return B_OK;
}


static status_t
read_firmware_file(const char* name, uint8** _data, size_t* _size)
{
	static const directory_which kDirectories[] = {
		B_SYSTEM_NONPACKAGED_DATA_DIRECTORY,
		B_SYSTEM_DATA_DIRECTORY
	};

	char path[B_PATH_NAME_LENGTH];
	int fd = -1;
	for (size_t i = 0; i < B_COUNT_OF(kDirectories) && fd < 0; i++) {
		if (find_directory(kDirectories[i], -1, false, path, sizeof(path))
				!= B_OK) {
			continue;
		}
		strlcat(path, "/firmware/h2generic/", sizeof(path));
		strlcat(path, name, sizeof(path));
		fd = open(path, O_RDONLY);
	}

	if (fd < 0)
		return B_ENTRY_NOT_FOUND;

	off_t size = lseek(fd, 0, SEEK_END);
	if (size <= 0 || size > MAX_FIRMWARE_SIZE) {
		close(fd);
		return B_BAD_DATA;
	}
	lseek(fd, 0, SEEK_SET);

	uint8* data = (uint8*)malloc(size);
	if (data == NULL) {
		close(fd);
		return B_NO_MEMORY;
	}

	ssize_t bytesRead = read(fd, data, size);
	close(fd);
	if (bytesRead != size) {
		free(data);
		return B_IO_ERROR;
	}

	*_data = data;
	*_size = size;
	return B_OK;
}


// Reads the patch file and the config file and returns the patch for
// \a romVersion with the config appended.
static status_t
prepare_patch(realtek_loader* loader, uint8 romVersion, uint8** _patch,
	size_t* _length)
{
	const realtek_chip* chip = loader->chip;

	uint8* file;
	size_t fileSize;
	status_t status = read_firmware_file(chip->firmware, &file, &fileSize);
	if (status != B_OK) {
		ERROR("realtek: cannot read firmware file %s: %s\n", chip->firmware,
			strerror(status));
		return status;
	}

	// the config file is not needed by every controller
	uint8* config = NULL;
	size_t configSize = 0;
	if (chip->config != NULL
		&& read_firmware_file(chip->config, &config, &configSize) != B_OK) {
		config = NULL;
		configSize = 0;
	}

	uint8* patch;
	size_t patchLength;
	rtlbt_patch_info info;
	status = rtlbt_parse_v2(file, fileSize, romVersion, 0, configSize,
		&patch, &patchLength, &info);
	free(file);
	if (status == B_OK && (info.project_id != chip->project_id
			|| rtlbt_project_lmp_subversion(info.project_id)
				!= chip->lmp_subversion)) {
		info.error = "the file is for another controller";
		free(patch);
		status = B_BAD_DATA;
	}
	if (status != B_OK) {
		ERROR("realtek: %s: %s (project %" B_PRId32 ")\n", chip->firmware,
			info.error, info.project_id);
		free(config);
		return status;
	}

	if (configSize > 0)
		memcpy(patch + patchLength, config, configSize);
	free(config);

	ERROR("realtek: %s: version %02x%02x%02x%02x-%02x%02x%02x%02x, "
		"%" B_PRIuSIZE " bytes for ROM version %u, config %s (%" B_PRIuSIZE
		" bytes)\n", chip->firmware, info.fw_version[0], info.fw_version[1],
		info.fw_version[2], info.fw_version[3], info.fw_version[4],
		info.fw_version[5], info.fw_version[6], info.fw_version[7],
		patchLength, romVersion, configSize > 0 ? chip->config : "none",
		configSize);

	*_patch = patch;
	*_length = patchLength + configSize;
	return B_OK;
}


static status_t
download_patch(realtek_loader* loader, const uint8* patch, size_t length)
{
	uint8 params[1 + RTLBT_FRAGMENT_SIZE];
	uint8 reply[2];
	size_t count = rtlbt_fragment_count(length);

	for (size_t fragment = 0; fragment < count; fragment++) {
		size_t fragmentLength = rtlbt_fragment_length(fragment, count,
			length);
		params[0] = rtlbt_fragment_index(fragment, count);
		memcpy(params + 1, patch, fragmentLength);
		patch += fragmentLength;

		size_t replyLength;
		status_t status = realtek_command(loader, REALTEK_OP_DOWNLOAD, params,
			1 + fragmentLength, reply, sizeof(reply), &replyLength);
		if (status != B_OK) {
			ERROR("realtek: download command %" B_PRIuSIZE " of %"
				B_PRIuSIZE " failed\n", fragment + 1, count);
			return status;
		}
		if (replyLength >= 2 && reply[1] != params[0]) {
			ERROR("realtek: download command %" B_PRIuSIZE ": index 0x%02x "
				"acknowledged as 0x%02x\n", fragment + 1, params[0], reply[1]);
		}
	}

	return B_OK;
}


static status_t
setup_controller(realtek_loader* loader)
{
	const realtek_chip* chip = loader->chip;

	uint16 lmpSubversion;
	uint16 hciRevision;
	uint8 hciVersion;
	uint16 manufacturer;
	status_t status = read_local_version(loader, &lmpSubversion, &hciRevision,
		&hciVersion, &manufacturer);
	if (status != B_OK)
		return status;

	if (manufacturer != REALTEK_MANUFACTURER) {
		ERROR("realtek: manufacturer 0x%04x is not Realtek\n", manufacturer);
		return B_NOT_SUPPORTED;
	}
	if (lmpSubversion != chip->lmp_subversion
		|| hciRevision != chip->hci_revision || hciVersion != chip->hci_version) {
		// a patched controller reports the patch version here
		ERROR("realtek: firmware 0x%04x%04x is running\n", lmpSubversion,
			hciRevision);
		return B_OK;
	}

	// status and ROM version, or status and a 16 bit register value
	uint8 reply[3];
	size_t replyLength;
	status = realtek_command(loader, REALTEK_OP_READ_ROM_VERSION, NULL, 0,
		reply, sizeof(reply), &replyLength);
	if (status != B_OK)
		return status;
	if (replyLength < 2) {
		ERROR("realtek: ROM version reply has %" B_PRIuSIZE " bytes\n",
			replyLength);
		return B_BAD_DATA;
	}
	uint8 romVersion = reply[1];

	// key id 0 is a consumer part; secure parts need patch sections this
	// loader does not handle
	static const uint8 kKeyIdParams[5] = { 0x10,
		REALTEK_KEY_ID_REGISTER & 0xff, (REALTEK_KEY_ID_REGISTER >> 8) & 0xff,
		(REALTEK_KEY_ID_REGISTER >> 16) & 0xff,
		(REALTEK_KEY_ID_REGISTER >> 24) & 0xff };
	status = realtek_command(loader, REALTEK_OP_READ_REGISTER, kKeyIdParams,
		sizeof(kKeyIdParams), reply, sizeof(reply), &replyLength);
	if (status != B_OK)
		return status;
	if (replyLength < sizeof(reply)) {
		ERROR("realtek: key id reply has %" B_PRIuSIZE " bytes\n",
			replyLength);
		return B_BAD_DATA;
	}
	if (reply[1] != 0) {
		ERROR("realtek: key id %u: secure parts are not supported\n",
			reply[1]);
		return B_NOT_SUPPORTED;
	}

	ERROR("realtek: ROM code, hci_revision 0x%04x lmp_subversion 0x%04x, "
		"ROM version %u\n", hciRevision, lmpSubversion, romVersion);

	uint8* patch;
	size_t length;
	status = prepare_patch(loader, romVersion, &patch, &length);
	if (status != B_OK)
		return status;

	bigtime_t start = system_time();
	status = download_patch(loader, patch, length);
	free(patch);
	if (status != B_OK) {
		ERROR("realtek: firmware download failed: %s; the controller stays "
			"in its ROM code\n", strerror(status));
		return status;
	}

	status = read_local_version(loader, &lmpSubversion, &hciRevision,
		&hciVersion, &manufacturer);
	if (status != B_OK)
		return status;
	if (lmpSubversion == chip->lmp_subversion
		&& hciRevision == chip->hci_revision) {
		ERROR("realtek: the controller still reports its ROM code after "
			"the download\n");
		return B_ERROR;
	}

	status = realtek_command(loader, REALTEK_OP_RESET, NULL, 0);
	if (status != B_OK)
		return status;

	ERROR("realtek: firmware 0x%04x%04x is running, downloaded in %"
		B_PRIdBIGTIME " ms\n", lmpSubversion, hciRevision,
		(system_time() - start) / 1000);
	return B_OK;
}


static const realtek_chip*
find_chip(const usb_device_descriptor* descriptor)
{
	for (size_t i = 0; i < B_COUNT_OF(kRealtekChips); i++) {
		if (descriptor->vendor_id == kRealtekChips[i].vendor_id
			&& descriptor->product_id == kRealtekChips[i].product_id) {
			return &kRealtekChips[i];
		}
	}
	return NULL;
}


bool
realtek_needs_firmware(const usb_device_descriptor* descriptor)
{
	return find_chip(descriptor) != NULL;
}


status_t
realtek_load_firmware(bt_usb_dev* bdev)
{
	const realtek_chip* chip
		= find_chip(usb->get_device_descriptor(bdev->dev));
	if (chip == NULL || bdev->intr_in_ep == NULL)
		return B_NOT_SUPPORTED;

	realtek_loader* loader
		= (realtek_loader*)calloc(1, sizeof(realtek_loader));
	if (loader == NULL)
		return B_NO_MEMORY;

	loader->bdev = bdev;
	loader->chip = chip;
	mutex_init(&loader->lock, "h2generic realtek events");

	status_t status = B_OK;
	loader->eventSem = create_sem(0, "h2generic realtek events");
	if (loader->eventSem < 0)
		status = B_NO_MORE_SEMS;

	if (status == B_OK)
		status = start_rx(loader);
	if (status == B_OK)
		status = setup_controller(loader);

	stop_rx(loader);

	// A receive callback can still use the loader, so keep it.
	if (atomic_get(&loader->pendingRx) > 0)
		return status != B_OK ? status : B_ERROR;

	if (loader->eventSem >= 0)
		delete_sem(loader->eventSem);
	mutex_destroy(&loader->lock);
	free(loader);

	return status;
}
