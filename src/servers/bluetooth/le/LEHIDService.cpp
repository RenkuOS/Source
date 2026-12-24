/*
 * Copyright 2026, The RenkuOS authors.
 * SPDX-License-Identifier: MIT
 */


#include "LEHIDService.h"

#include <string.h>

#include "LELog.h"


namespace Bluetooth {


static const uint16 kHIDService = 0x1812;
static const uint16 kBatteryService = 0x180f;
static const uint16 kBatteryLevelCharacteristic = 0x2a19;
static const uint16 kReportMapCharacteristic = 0x2a4b;
static const uint16 kReportCharacteristic = 0x2a4d;
static const uint16 kReportReferenceDescriptor = 0x2908;
static const uint16 kClientConfigurationDescriptor = 0x2902;
static const uint8 kInputReport = 1;
static const uint8 kNotifyProperty = 0x10;
static const size_t kMaximumReports = 32;

#define LOG(level, format, args...) LELog(level, "hid", format, ##args)


LEHIDService::LEHIDService()
	:
	fBatteryHandle(0),
	fBatteryConfiguration(0)
{
}


/*!	The HID service (HOGP 1.0, 4.4 to 4.8): the report map (read in parts
	with Read Blob, as it is longer than the 23 byte MTU), and every input
	report with its Report Reference (ID and type) and its client
	configuration descriptor. A report the device describes wrongly is
	skipped rather than the whole device lost.
*/
status_t
LEHIDService::Discover(LEAttributeClient& client)
{
	fReportMap.clear();
	fInputReports.clear();
	fBatteryHandle = fBatteryConfiguration = 0;

	std::vector<LEPrimaryService> services;
	status_t status = client.DiscoverPrimaryServices(services);
	if (status != B_OK) {
		LOG(LE_LOG_ERROR, "service discovery failed: %s", strerror(status));
		return status;
	}

	const LEPrimaryService* hid = NULL;
	for (size_t i = 0; i < services.size(); i++) {
		LOG(LE_LOG_INFO, "service 0x%04x, handles 0x%x-0x%x",
			services[i].uuid16, services[i].startHandle,
			services[i].endHandle);
		if (services[i].uuid16 == kBatteryService && fBatteryHandle == 0)
			_DiscoverBattery(client, services[i]);
		if (services[i].uuid16 == kHIDService && hid == NULL)
			hid = &services[i];
	}
	if (hid == NULL)
		return B_ENTRY_NOT_FOUND;

	std::vector<LECharacteristic> characteristics;
	status = client.DiscoverCharacteristics(hid->startHandle, hid->endHandle,
		characteristics);
	if (status != B_OK)
		return status;

	for (size_t i = 0; i < characteristics.size(); i++) {
		const LECharacteristic& characteristic = characteristics[i];
		uint16 end = i + 1 < characteristics.size()
			? characteristics[i + 1].declarationHandle - 1 : hid->endHandle;

		if (characteristic.uuid16 == kReportMapCharacteristic) {
			status = client.ReadAttribute(characteristic.valueHandle,
				fReportMap);
			if (status != B_OK || fReportMap.empty()) {
				LOG(LE_LOG_ERROR, "reading the report map failed: %s (ATT "
					"error 0x%x)", strerror(status), client.LastATTError());
				return status != B_OK ? status : B_BAD_DATA;
			}
			LOG(LE_LOG_INFO, "report map: %u bytes",
				(unsigned)fReportMap.size());
			LELogHex(LE_LOG_DEBUG, "hid", "report map", &fReportMap[0],
				fReportMap.size());
			continue;
		}
		if (characteristic.uuid16 != kReportCharacteristic
			|| (characteristic.properties & kNotifyProperty) == 0
			|| characteristic.valueHandle >= end
			|| fInputReports.size() >= kMaximumReports)
			continue;

		uint16 reference;
		std::vector<uint8> value;
		if (client.FindDescriptor(characteristic.valueHandle + 1, end,
				kReportReferenceDescriptor, reference) != B_OK
			|| client.ReadAttribute(reference, value) != B_OK
			|| value.size() != 2) {
			LOG(LE_LOG_INFO, "report 0x%x: no Report Reference; skipped",
				characteristic.valueHandle);
			continue;
		}
		if (value[1] != kInputReport)
			continue;

		LEHIDInputReport report;
		report.valueHandle = characteristic.valueHandle;
		report.reportID = value[0];
		if (client.FindDescriptor(characteristic.valueHandle + 1, end,
				kClientConfigurationDescriptor, report.configurationHandle)
				!= B_OK) {
			LOG(LE_LOG_INFO, "input report %u: no client configuration; "
				"skipped", report.reportID);
			continue;
		}
		LOG(LE_LOG_INFO, "input report %u at 0x%x", report.reportID,
			report.valueHandle);
		fInputReports.push_back(report);
	}

	return fReportMap.empty() || fInputReports.empty()
		? B_ENTRY_NOT_FOUND : B_OK;
}


/*!	Turns on the notifications of the input reports, and of the battery
	level if it has them.
*/
status_t
LEHIDService::EnableInputReports(LEAttributeClient& client) const
{
	if (fInputReports.empty())
		return B_NO_INIT;
	const uint8 notify[2] = { 1, 0 };
	for (size_t i = 0; i < fInputReports.size(); i++) {
		status_t status = client.WriteAttribute(
			fInputReports[i].configurationHandle, notify, sizeof(notify));
		if (status != B_OK) {
			LOG(LE_LOG_ERROR, "enabling input report %u failed: %s",
				fInputReports[i].reportID, strerror(status));
			return status;
		}
	}
	if (fBatteryConfiguration != 0) {
		client.WriteAttribute(fBatteryConfiguration, notify,
			sizeof(notify));
	}
	return B_OK;
}


status_t
LEHIDService::Archive(BMessage& archive) const
{
	archive.MakeEmpty();
	if (fReportMap.empty())
		return B_NO_INIT;
	archive.AddData("report_map", B_RAW_TYPE, &fReportMap[0],
		fReportMap.size());
	for (size_t i = 0; i < fInputReports.size(); i++) {
		BMessage report;
		report.AddUInt16("value", fInputReports[i].valueHandle);
		report.AddUInt16("configuration",
			fInputReports[i].configurationHandle);
		report.AddUInt8("id", fInputReports[i].reportID);
		archive.AddMessage("input", &report);
	}
	archive.AddUInt16("battery", fBatteryHandle);
	archive.AddUInt16("battery_configuration", fBatteryConfiguration);
	return B_OK;
}


status_t
LEHIDService::Unarchive(const BMessage& archive)
{
	fReportMap.clear();
	fInputReports.clear();
	const void* data;
	ssize_t size;
	if (archive.FindData("report_map", B_RAW_TYPE, &data, &size) != B_OK
		|| size <= 0)
		return B_BAD_DATA;
	fReportMap.assign((const uint8*)data, (const uint8*)data + size);
	BMessage report;
	for (int32 i = 0; archive.FindMessage("input", i, &report) == B_OK; i++) {
		LEHIDInputReport input;
		input.valueHandle = report.GetUInt16("value", 0);
		input.configurationHandle = report.GetUInt16("configuration", 0);
		input.reportID = report.GetUInt8("id", 0);
		if (input.valueHandle != 0 && input.configurationHandle != 0)
			fInputReports.push_back(input);
	}
	fBatteryHandle = archive.GetUInt16("battery", 0);
	fBatteryConfiguration = archive.GetUInt16("battery_configuration", 0);
	return fInputReports.empty() ? B_BAD_DATA : B_OK;
}


bool
LEHIDService::UsesReportIDs() const
{
	for (size_t i = 0; i < fInputReports.size(); i++) {
		if (fInputReports[i].reportID != 0)
			return true;
	}
	return false;
}


const LEHIDInputReport*
LEHIDService::FindInputReport(uint16 valueHandle) const
{
	for (size_t i = 0; i < fInputReports.size(); i++) {
		if (fInputReports[i].valueHandle == valueHandle)
			return &fInputReports[i];
	}
	return NULL;
}


void
LEHIDService::_DiscoverBattery(LEAttributeClient& client,
	const LEPrimaryService& service)
{
	// optional: a failure here costs the battery level, not the device
	std::vector<LECharacteristic> characteristics;
	if (client.DiscoverCharacteristics(service.startHandle,
			service.endHandle, characteristics) != B_OK)
		return;
	for (size_t i = 0; i < characteristics.size(); i++) {
		const LECharacteristic& level = characteristics[i];
		if (level.uuid16 != kBatteryLevelCharacteristic)
			continue;
		fBatteryHandle = level.valueHandle;
		uint16 end = i + 1 < characteristics.size()
			? characteristics[i + 1].declarationHandle - 1 : service.endHandle;
		uint16 configuration;
		if ((level.properties & kNotifyProperty) != 0
			&& end > level.valueHandle
			&& client.FindDescriptor(level.valueHandle + 1, end,
				kClientConfigurationDescriptor, configuration) == B_OK)
			fBatteryConfiguration = configuration;
		std::vector<uint8> value;
		if (client.ReadAttribute(level.valueHandle, value) == B_OK
			&& value.size() == 1)
			LOG(LE_LOG_INFO, "battery %u %%", value[0]);
		return;
	}
}


} // namespace Bluetooth
