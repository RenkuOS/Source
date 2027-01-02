/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


#include "LEManagerPrivate.h"

#include <errno.h>
#include <fcntl.h>
#include <new>
#include <stdio.h>

#include <Autolock.h>

#include <bluetoothserver_p.h>
#include <bluetooth_hid.h>

#include "LEHIDService.h"
#include "LESMPChannel.h"


using namespace Bluetooth;


/*!	What runs on a secured link until it goes away, or is no longer encrypted
	(then it is ended): HID over GATT (HOGP)
	into the bluetooth_hid driver, which publishes the mice, keyboards and
	game pads of the report map as USB HID devices are, for input_server.
	The HID layout of a bonded device is kept with its bond and used again
	on the next connection.
*/
void
LEManager::_RunLink(LELink* link, const BMessenger* listener,
	bigtime_t reportUntil, BMessage* result)
{
	// the ATT client takes the worker's end of the ATT pair
	LEAttributeClient client;
	{
		BAutolock locker(fLock);
		client.AdoptConnectedSocket(link->att[0]);
		link->att[0] = -1;
	}
	char address[18];
	LEAddressString(link->address.b, address);

	LEBond bond;
	bool bonded = fBonds.Find(link->address, link->addressType, bond);
	SMPClearSecret(bond.ltk, sizeof(bond.ltk));
	LEHIDService hid;
	status_t status = B_ENTRY_NOT_FOUND;
	if (bonded && !bond.services.IsEmpty()
		&& hid.Unarchive(bond.services) == B_OK) {
		status = hid.EnableInputReports(client);
		if (status != B_OK) {
			LOG(LE_LOG_INFO, "%s: the saved HID layout does not fit: "
				"discovering it again", address);
		}
	}
	if (status != B_OK) {
		client.ExchangeMTU(kATTMTU);
		status = hid.Discover(client);
		if (status == B_OK)
			status = hid.EnableInputReports(client);
		BMessage archive;
		if (status == B_OK && bonded && hid.Archive(archive) == B_OK)
			fBonds.SetServices(bond.address, archive);
	}

	int control = -1;
	if (status == B_OK) {
		const std::vector<uint8>& map = hid.ReportMap();
		bluetooth_hid_create_info* info
			= new(std::nothrow) bluetooth_hid_create_info;
		control = open(BLUETOOTH_HID_CONTROL_PATH, O_RDWR);
		if (info == NULL || map.size() > BLUETOOTH_HID_MAX_DESCRIPTOR)
			status = B_NO_MEMORY;
		else if (control < 0)
			status = errno;
		else {
			memset(info, 0, sizeof(*info));
			info->descriptor_length = map.size();
			memcpy(info->descriptor, &map[0], map.size());
			if (ioctl(control, BLUETOOTH_HID_CREATE, info, sizeof(*info)) != 0)
				status = errno;
		}
		delete info;
		if (status != B_OK && control >= 0) {
			close(control);
			control = -1;
		}
	}
	LOG(status == B_OK ? LE_LOG_INFO : LE_LOG_ERROR, "%s: HID over GATT: %s "
		"(%" B_PRId32 " input reports)", address, strerror(status),
		hid.CountInputReports());
	if (result != NULL) {
		result->AddInt32("hid", status);
		if (listener != NULL)
			listener->SendMessage(result, (BHandler*)NULL, kListenerTimeout);
	}

	// the input reports, as they come; the ATT client answers what the
	// device asks meanwhile. Each came over the encrypted link: the
	// dispatcher gives the ATT client nothing else (LEPassesToLink()).
	bool usesIDs = hid.UsesReportIDs();
	while (true) {
		fLock.Lock();
		bool secured = !link->gone && link->encrypted;
		fLock.Unlock();
		if (!secured)
			break;

		uint16 handle;
		std::vector<uint8> value;
		status_t received = client.ReadNotification(handle, value);
		if (received == B_TIMED_OUT)
			continue;
		if (received != B_OK) {
			if (received == B_DEV_NOT_READY)
				break;
			// not for ever, and not at full speed: the link may be going
			snooze(100000);
			continue;
		}
		const LEHIDInputReport* input = hid.FindInputReport(handle);
		if (input == NULL) {
			if (handle == hid.BatteryHandle() && value.size() == 1)
				LOG(LE_LOG_INFO, "%s: battery %u %%", address, value[0]);
			continue;
		}

		uint8 report[BLUETOOTH_HID_MAX_REPORT];
		size_t length = 0;
		if (usesIDs)
			report[length++] = input->reportID;
		for (size_t i = 0; i < value.size() && length < sizeof(report); i++)
			report[length++] = value[i];
		if (control >= 0 && length > 0)
			write(control, report, length);
		if (listener != NULL && system_time() < reportUntil) {
			BMessage notice(BT_MSG_LE_HID_REPORT);
			notice.AddUInt8("report_id", input->reportID);
			notice.AddData("report", B_RAW_TYPE, report, length);
			listener->SendMessage(&notice, (BHandler*)NULL, kListenerTimeout);
		}
	}

	// closing it removes the device
	if (control >= 0)
		close(control);
	LOG(LE_LOG_INFO, "%s: link served until it %s", address,
		link->gone ? "went" : "was no longer encrypted");
	if (!link->encrypted)
		_Disconnect(link);
}
