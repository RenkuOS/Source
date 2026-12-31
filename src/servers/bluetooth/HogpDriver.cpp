/*
 * Copyright 2026, Felipe De Bene
 * SPDX-License-Identifier: MIT
 */


#include "HogpDriver.h"

#include <errno.h>
#include <fcntl.h>
#include <new>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <bluetooth_hid.h>

#include "Debug.h"
#include "SmpPairing.h"


// The HID service and what is in it (HOGP 1.0, HID Service 2.*)
static const uint16 kUuidHidService = 0x1812;
static const uint16 kUuidGapService = 0x1800;
static const uint16 kUuidPreferredConnectionParameters = 0x2a04;
static const uint16 kUuidReportMap = 0x2a4b;
static const uint16 kUuidReport = 0x2a4d;
static const uint16 kUuidProtocolMode = 0x2a4e;
static const uint16 kUuidCccd = 0x2902;
static const uint16 kUuidReportReference = 0x2908;

static const uint8 kReportTypeInput = 0x01;
static const uint8 kProtocolModeReport = 0x01;
static const uint8 kPropertyNotify = 0x10;


struct HogpDriver::Report {
	HogpDriver*	driver;
	uint16		valueHandle;
	uint16		cccdHandle;
	uint8		id;
	uint8		type;
};


HogpDriver::HogpDriver(const bdaddr_t& peer, uint8 addressType,
	SmpPairing* pairing, int32* aborted)
	:
	fPeer(peer),
	fAddressType(addressType),
	fPairing(pairing),
	fClient(peer),
	fControlDevice(-1),
	fTriedPairing(false),
	fUsesReportIDs(false),
	fReports(4)
{
	fClient.SetAbortFlag(aborted);
}


HogpDriver::~HogpDriver()
{
	if (fControlDevice >= 0)
		close(fControlDevice);
}


/*!	Sets the device up and then pumps its input reports into the
	bluetooth_hid driver, until the connection is gone. Blocks for the
	life of the device.
*/
status_t
HogpDriver::Run()
{
	status_t status = _Setup();
	if (status != B_OK) {
		TRACE_BT("HOGP: giving up on the device: %s\n", strerror(status));
		return status;
	}

	status = fClient.ServeNotifications();
	TRACE_BT("HOGP: the device went away (%s)\n", strerror(status));

	// closing the control device takes the published input devices down
	close(fControlDevice);
	fControlDevice = -1;
	return status == ENOTCONN ? B_OK : status;
}


/*!	Whether the report descriptor declares Report IDs: then every report
	the HID parser gets must carry its ID in the first byte.
	(Mirrors what HIDParser::ParseReportDescriptor sets fUsesReportIDs
	from: a Report ID global item, long items skipped.)
*/
bool
HogpDriver::DescriptorUsesReportIDs(const uint8* descriptor, size_t length)
{
	size_t position = 0;
	while (position < length) {
		uint8 item = descriptor[position++];
		if (item == 0xfe) {
			// a long item: data size, tag, then the data
			if (position + 2 > length)
				return false;
			position += 2 + descriptor[position];
			continue;
		}

		if ((item & 0xfc) == 0x84) {
			// the Report ID global item (type global, tag 8)
			return true;
		}

		size_t size = item & 0x03;
		position += size == 3 ? 4 : size;
	}
	return false;
}


status_t
HogpDriver::_Setup()
{
	status_t status = fClient.Connect();
	if (status != B_OK)
		return status;
	status = fClient.ExchangeMtu();
	if (status != B_OK)
		return status;

	// A bonded device is a HID device we drove before: encrypt right away,
	// its characteristics want an encrypted link. Anything else is probed
	// for the HID service first, in the clear: pairing writes keys on both
	// sides, which must not happen just to learn the device is not for us.
	bool encrypted = false;
	if (fPairing == NULL)
		TRACE_BT("HOGP: no SMP pairing to encrypt with (server setup?)\n");
	else if (fPairing->IsBonded(fPeer))
		encrypted = fPairing->EncryptFromBond(fPeer) == B_OK;

	BObjectList<GattService, true> services(2);
	status = fClient.DiscoverPrimaryServices(kUuidHidService, services);
	if (status == B_PERMISSION_DENIED && !encrypted && _PairAndRetry()) {
		// the device refuses even the discovery in the clear (Insufficient
		// Authentication or Encryption): it is worth a pairing after all
		encrypted = true;
		status = fClient.DiscoverPrimaryServices(kUuidHidService, services);
	}
	if (status != B_OK)
		return status;
	if (services.CountItems() == 0) {
		TRACE_BT("HOGP: the device has no HID service\n");
		return kHogpNotHidDevice;
	}
	// a composite device may have more HID services; only the first one is
	// driven for now
	GattService* service = services.ItemAt(0);

	// The HID service is there, and it wants an encrypted link (Logitech
	// refuses everything without one): pair now when the bond has not
	// already encrypted. A failure is not yet fatal, the secured reads
	// below get one more try.
	if (!encrypted && fPairing != NULL)
		encrypted = fPairing->PairAndEncrypt(fPeer, fAddressType) == B_OK;
	if (!encrypted)
		TRACE_BT("HOGP: no encrypted link yet, trying in the clear\n");

	uint16 reportMapHandle = 0;
	uint16 protocolModeHandle = 0;
	status = _DiscoverReports(service->startHandle, service->endHandle,
		&reportMapHandle, &protocolModeHandle);
	if (status != B_OK)
		return status;
	if (reportMapHandle == 0) {
		TRACE_BT("HOGP: the HID service has no Report Map\n");
		return B_ENTRY_NOT_FOUND;
	}

	// The Battery Service (0x180f), HID Information (0x2a4a) and the HID
	// Control Point (0x2a4c, suspend) are left alone for now.

	BMallocIO reportMap;
	status = fClient.ReadValue(reportMapHandle, reportMap);
	if (status == B_PERMISSION_DENIED && _PairAndRetry())
		status = fClient.ReadValue(reportMapHandle, reportMap);
	if (status != B_OK) {
		// a device that keeps refusing here could still serve the fixed
		// Boot Protocol reports; that fallback does not exist yet
		TRACE_BT("HOGP: cannot read the Report Map: %s\n", strerror(status));
		return status;
	}
	size_t mapLength = reportMap.BufferLength();
	if (mapLength == 0 || mapLength > BLUETOOTH_HID_MAX_DESCRIPTOR)
		return B_BAD_DATA;
	fUsesReportIDs = DescriptorUsesReportIDs(
		(const uint8*)reportMap.Buffer(), mapLength);

	// Report Protocol, in case the device sits in Boot Protocol; a Write
	// Command, as HOGP wants for this characteristic
	if (protocolModeHandle != 0) {
		fClient.WriteValue(protocolModeHandle, &kProtocolModeReport, 1,
			false);
	}

	// hand the device to the bluetooth_hid driver before the first
	// notification can come
	bluetooth_hid_create_info* info
		= new(std::nothrow) bluetooth_hid_create_info;
	if (info == NULL)
		return B_NO_MEMORY;
	info->descriptor_length = mapLength;
	memcpy(info->descriptor, reportMap.Buffer(), mapLength);

	fControlDevice = open(BLUETOOTH_HID_CONTROL_PATH, O_RDWR);
	if (fControlDevice < 0) {
		delete info;
		return errno;
	}
	if (ioctl(fControlDevice, BLUETOOTH_HID_CREATE, info,
			sizeof(*info)) < 0) {
		status = errno;
		delete info;
		close(fControlDevice);
		fControlDevice = -1;
		return status;
	}
	delete info;

	// now let the input reports flow
	int32 enabled = 0;
	for (int32 i = 0; i < fReports.CountItems(); i++) {
		Report* report = fReports.ItemAt(i);
		if (report->type != kReportTypeInput || report->cccdHandle == 0)
			continue;

		fClient.RegisterNotification(report->valueHandle, _NotificationHook,
			report);

		const uint8 kEnable[2] = { 0x01, 0x00 };
		status = fClient.WriteValue(report->cccdHandle, kEnable, 2, true);
		if (status == B_PERMISSION_DENIED && _PairAndRetry()) {
			status = fClient.WriteValue(report->cccdHandle, kEnable, 2,
				true);
		}
		if (status != B_OK) {
			TRACE_BT("HOGP: cannot enable the notifications of report %u: "
				"%s\n", report->id, strerror(status));
			continue;
		}
		enabled++;
	}
	if (enabled == 0) {
		close(fControlDevice);
		fControlDevice = -1;
		return B_ERROR;
	}

	TRACE_BT("HOGP: %" B_PRId32 " input report(s) running, report IDs %s\n",
		enabled, fUsesReportIDs ? "on" : "off");

	// the device is running: let it have the connection parameters it
	// needs to sleep without losing the link
	_UpdateConnectionParameters();
	return B_OK;
}


/*!	Grants the device the connection parameters it prefers - above all the
	slave latency that lets it sleep. The link came up with latency 0: an
	idle mouse that naps misses connection events until the controller
	times the link out within minutes. What the device wants is in the GAP
	Peripheral Preferred Connection Parameters characteristic (0x2a04);
	without one it still gets a latency good for a HID device. (The device
	also asks by an L2CAP Connection Parameter Update Request, which the
	kernel accepts but nobody acts on - no path leads from that handler up
	here yet; the read covers the HID devices in practice, they advertise
	their preferences there.)
*/
void
HogpDriver::_UpdateConnectionParameters()
{
	if (fPairing == NULL)
		return;

	// what is granted when the device does not say: the intervals the LE
	// Create Connection asked for, latency for ~1.5 s naps, a timeout
	// with room to spare
	uint16 intervalMin = 0x0018;	// 30 ms, in units of 1.25 ms
	uint16 intervalMax = 0x0028;	// 50 ms
	uint16 latency = 30;			// connection events the device may skip
	uint16 timeout = 0x0258;		// 6 s, in units of 10 ms

	BObjectList<GattService, true> services(1);
	if (fClient.DiscoverPrimaryServices(kUuidGapService, services) == B_OK
		&& services.CountItems() > 0) {
		GattService* gap = services.ItemAt(0);
		BObjectList<GattCharacteristic, true> characteristics(8);
		if (fClient.DiscoverCharacteristics(gap->startHandle,
				gap->endHandle, characteristics) != B_OK)
			characteristics.MakeEmpty();
		for (int32 i = 0; i < characteristics.CountItems(); i++) {
			GattCharacteristic* characteristic = characteristics.ItemAt(i);
			if (characteristic->uuid16 != kUuidPreferredConnectionParameters)
				continue;

			BMallocIO value;
			if (fClient.ReadValue(characteristic->valueHandle, value) == B_OK
				&& value.BufferLength() >= 8) {
				// min and max interval, latency, timeout: four little-endian
				// uint16, 0xffff where the device has no preference
				const uint8* bytes = (const uint8*)value.Buffer();
				uint16 given[4];
				for (int32 j = 0; j < 4; j++)
					given[j] = bytes[2 * j] | (bytes[2 * j + 1] << 8);
				TRACE_BT("HOGP: the device prefers interval %u-%u latency %u"
					" timeout %u\n", given[0], given[1], given[2], given[3]);

				// each field in the range the spec allows replaces the
				// default (intervals 7.5 ms to 4 s, latency to 499,
				// timeout 100 ms to 32 s)
				if (given[0] >= 0x0006 && given[0] <= 0x0c80)
					intervalMin = given[0];
				if (given[1] >= 0x0006 && given[1] <= 0x0c80)
					intervalMax = given[1];
				if (given[2] <= 0x01f3)
					latency = given[2];
				if (given[3] >= 0x000a && given[3] <= 0x0c80)
					timeout = given[3];
			}
			break;
		}
	}

	// a device that names only its minimum (max absent or 0xffff) means
	// "at least this slow": raise the ceiling to it, never undercut it
	if (intervalMin > intervalMax)
		intervalMax = intervalMin;

	// The controller refuses parameters the link cannot survive: the
	// supervision timeout must cover two full latency stretches,
	// timeout * 10 ms > 2 * (1 + latency) * intervalMax * 1.25 ms, that
	// is timeout * 4 > (1 + latency) * intervalMax. A device whose own
	// numbers break it gets a longer timeout, or less latency when not
	// even the longest (32 s) is enough.
	uint32 stretch = (uint32)(latency + 1) * intervalMax;
	if ((uint32)timeout * 4 <= stretch) {
		if (stretch / 4 < 0x0c80)
			timeout = (uint16)(stretch / 4 + 1);
		else {
			timeout = 0x0c80;
			latency = (uint16)((uint32)timeout * 2 / intervalMax);
			if (latency > 0x01f3)
				latency = 0x01f3;
		}
	}

	status_t status = fPairing->UpdateConnectionParameters(fPeer,
		intervalMin, intervalMax, latency, timeout);
	if (status == B_OK) {
		TRACE_BT("HOGP: asked for interval %u-%u latency %u timeout %u\n",
			intervalMin, intervalMax, latency, timeout);
	} else
		TRACE_BT("HOGP: no connection update: %s\n", strerror(status));
}


/*!	Walks the characteristics of the HID service: remembers where the
	Report Map and the Protocol Mode live and collects every Report with
	its CCCD and its Report Reference (the report's ID and type).
*/
status_t
HogpDriver::_DiscoverReports(uint16 serviceStart, uint16 serviceEnd,
	uint16* reportMapHandle, uint16* protocolModeHandle)
{
	BObjectList<GattCharacteristic, true> characteristics(16);
	status_t status = fClient.DiscoverCharacteristics(serviceStart,
		serviceEnd, characteristics);
	if (status != B_OK)
		return status;

	for (int32 i = 0; i < characteristics.CountItems(); i++) {
		GattCharacteristic* characteristic = characteristics.ItemAt(i);
		if (characteristic->uuid16 == kUuidReportMap)
			*reportMapHandle = characteristic->valueHandle;
		else if (characteristic->uuid16 == kUuidProtocolMode)
			*protocolModeHandle = characteristic->valueHandle;
		if (characteristic->uuid16 != kUuidReport)
			continue;

		// its descriptors sit between its value and the next declaration
		uint16 descriptorStart = characteristic->valueHandle + 1;
		uint16 descriptorEnd = i + 1 < characteristics.CountItems()
			? characteristics.ItemAt(i + 1)->declarationHandle - 1
			: serviceEnd;

		Report* report = new(std::nothrow) Report;
		if (report == NULL || !fReports.AddItem(report)) {
			delete report;
			return B_NO_MEMORY;
		}
		report->driver = this;
		report->valueHandle = characteristic->valueHandle;
		report->cccdHandle = 0;
		report->id = 0;
		// without a Report Reference (HOGP wants one on every Report),
		// take a notifying characteristic for the one input report
		report->type = (characteristic->properties & kPropertyNotify) != 0
			? kReportTypeInput : 0;

		if (descriptorStart > descriptorEnd)
			continue;
		BObjectList<GattDescriptor, true> descriptors(4);
		status = fClient.FindDescriptors(descriptorStart, descriptorEnd,
			descriptors);
		if (status != B_OK)
			return status;

		for (int32 j = 0; j < descriptors.CountItems(); j++) {
			GattDescriptor* descriptor = descriptors.ItemAt(j);
			if (descriptor->uuid16 == kUuidCccd)
				report->cccdHandle = descriptor->handle;
			if (descriptor->uuid16 != kUuidReportReference)
				continue;

			BMallocIO reference;
			status = fClient.ReadValue(descriptor->handle, reference);
			if (status == B_PERMISSION_DENIED && _PairAndRetry())
				status = fClient.ReadValue(descriptor->handle, reference);
			if (status != B_OK)
				return status;
			if (reference.BufferLength() < 2)
				return B_BAD_DATA;

			report->id = ((const uint8*)reference.Buffer())[0];
			report->type = ((const uint8*)reference.Buffer())[1];
		}
	}
	return B_OK;
}


/*!	One more pairing attempt after an Insufficient Encryption or
	Authentication error, once per device.
*/
bool
HogpDriver::_PairAndRetry()
{
	if (fTriedPairing || fPairing == NULL)
		return false;
	fTriedPairing = true;

	return fPairing->PairAndEncrypt(fPeer, fAddressType) == B_OK;
}


/*!	An input report came: hand it to the driver, which wants it the way
	the HID parser reads it - with the report ID in front when the
	descriptor declares IDs. The notification carries the value bare, its
	ID lives in the Report Reference descriptor.
*/
void
HogpDriver::_NotificationHook(void* cookie, const uint8* value, size_t length)
{
	Report* report = (Report*)cookie;
	HogpDriver* driver = report->driver;
	if (driver->fControlDevice < 0 || length == 0)
		return;

	uint8 buffer[BLUETOOTH_HID_MAX_REPORT];
	const uint8* data = value;
	size_t total = length;
	if (driver->fUsesReportIDs) {
		if (length + 1 > sizeof(buffer))
			return;
		buffer[0] = report->id;
		memcpy(buffer + 1, value, length);
		data = buffer;
		total = length + 1;
	} else if (total > BLUETOOTH_HID_MAX_REPORT)
		return;

	write(driver->fControlDevice, data, total);
}


status_t
run_hogp_device(const bdaddr_t& peer, uint8 addressType,
	SmpPairing* pairing, int32* aborted)
{
	HogpDriver driver(peer, addressType, pairing, aborted);
	return driver.Run();
}
