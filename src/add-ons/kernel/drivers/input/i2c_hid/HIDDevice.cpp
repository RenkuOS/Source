/*
 * Copyright 2020, Jérôme Duval, jerome.duval@gmail.com.
 * Copyright 2008-2011, Michael Lotz <mmlr@mlotz.ch>
 * Distributed under the terms of the MIT license.
 */


//!	Driver for I2C Human Interface Devices.


#include "Driver.h"
#include "HIDDevice.h"
#include "HIDReport.h"
#include "HIDReportItem.h"
#include "HIDWriter.h"
#include "InputReadyLine.h"
#include "ProtocolHandler.h"

#include <usb/USB_hid.h>

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <new>


// As specified in https://learn.microsoft.com/en-us/windows-hardware/design/component-guidelines/touchscreen-required-hid-top-level-collections
#define HID_USAGE_MICROSOFT_THQA_CERTIFICATE 0xC5

// Poll interval of the input ready line while no report is ready.
static const bigtime_t kInputReadyPollInterval = 1000;

// Without an input ready line, the shortest time between two reads of the
// input register; the same as i2c_elan's kBlindPollInterval.
static const bigtime_t kBlindReadInterval = 8000;


HIDDevice::HIDDevice(uint16 descriptorAddress, i2c_device_interface* i2c,
	i2c_device i2cCookie, InputReadyLine* inputReady)
	:	fStatus(B_NO_INIT),
		fTransferLastschedule(0),
		fTransferScheduled(0),
		fFetchErrors(0),
		fTransferBufferSize(0),
		fTransferBuffer(NULL),
		fInputReady(inputReady),
		fOpenCount(0),
		fCookieCount(0),
		fRemoved(false),
		fParser(this),
		fProtocolHandlerCount(0),
		fProtocolHandlerList(NULL),
		fDescriptorAddress(descriptorAddress),
		fI2C(i2c),
		fI2CCookie(i2cCookie),
		fInputThread(-1),
		fStopInput(0)
{
	// fetch HID descriptor
	fStatus = _FetchBuffer((uint8*)&fDescriptorAddress,
		sizeof(fDescriptorAddress), &fDescriptor, sizeof(fDescriptor));
	if (fStatus != B_OK) {
		ERROR("failed to fetch HID descriptor\n");
		return;
	}

	// fetch HID Report descriptor

	HIDWriter descriptorWriter;

	uint16 descriptorLength = fDescriptor.wReportDescLength;
	fReportDescriptor = (uint8 *)malloc(descriptorLength);
	if (fReportDescriptor == NULL) {
		ERROR("failed to allocate buffer for report descriptor\n");
		fStatus = B_NO_MEMORY;
		return;
	}

	uint16 reportDescRegister = fDescriptor.wReportDescRegister;
	fStatus = _FetchBuffer((uint8*)&reportDescRegister,
		sizeof(reportDescRegister), fReportDescriptor,
		descriptorLength);
	if (fStatus != B_OK) {
		ERROR("failed tot get report descriptor\n");
		free(fReportDescriptor);
		return;
	}

#if 1
	// save report descriptor for troubleshooting
	char outputFile[128];
	sprintf(outputFile, "/tmp/i2c_hid_report_descriptor_%04x_%04x.bin",
		fDescriptor.wVendorID, fDescriptor.wProductID);
	int fd = open(outputFile, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		write(fd, fReportDescriptor, descriptorLength);
		close(fd);
	}
#endif

	status_t result = fParser.ParseReportDescriptor(fReportDescriptor,
		descriptorLength);
	free(fReportDescriptor);

	if (result != B_OK) {
		ERROR("parsing the report descriptor failed\n");
		fStatus = result;
		return;
	}

// enable for debugging hid reports
#if 0
	for (uint32 i = 0; i < fParser.CountReports(HID_REPORT_TYPE_ANY); i++)
		fParser.ReportAt(HID_REPORT_TYPE_ANY, i)->PrintToStream();
#endif

	fTransferBufferSize = fParser.MaxReportSize();
	if (fTransferBufferSize == 0) {
		TRACE_ALWAYS("report claims a report size of 0\n");
		return;
	}

	// The input register always starts with a 2 byte length.
	if (fDescriptor.wMaxInputLength < 2) {
		TRACE_ALWAYS("invalid maximum input length %" B_PRIu16 "\n",
			fDescriptor.wMaxInputLength);
		fStatus = B_BAD_DATA;
		return;
	}

	// The buffer has to hold both what the device may send as input and any
	// report the descriptor declares, behind the 2 byte length. The
	// allocation keeps its old 3 byte padding, which is not part of the
	// transfer buffer size and so never exposed to the device.
	fTransferBufferSize = max_c((size_t)fDescriptor.wMaxInputLength,
		fParser.MaxReportSize() + 2);
	fTransferBuffer = (uint8 *)malloc(fTransferBufferSize + 3);
	if (fTransferBuffer == NULL) {
		TRACE_ALWAYS("failed to allocate transfer buffer\n");
		fStatus = B_NO_MEMORY;
		return;
	}

	// Reset the device, as the specification asks of the host before it
	// uses it: some devices, like the Goodix touchpad 27c6:01e0, send no
	// input report until then. The device answers with a report of length
	// 0, which has to be read before anything else.
	if (_Reset() == B_OK)
		_WaitForResetResponse();
	else
		ERROR("failed to reset the device\n");

	for (uint32 i = 0; i < fParser.CountReports(HID_REPORT_TYPE_FEATURE); i++) {
		HIDReport *report = fParser.ReportAt(HID_REPORT_TYPE_FEATURE, i);

		// Toggle a trackpad into mouse mode: some trackpads ignore this, but
		// most then work as a mouse. TouchpadProtocolHandler switches a
		// Precision Touchpad to touchpad mode again when it takes it.
		HIDReportItem *deviceMode = report->FindItem(B_HID_USAGE_PAGE_DIGITIZER,
			B_HID_UID_DIG_DEVICE_MODE);

		if (deviceMode) {
			status_t result = _FetchFeatureReport(report);

			if (result != B_OK)
				continue;
			TRACE_ALWAYS("Found a trackpad mode configuration\n");

			if (deviceMode->Extract() == B_OK) {
				uint32 value = deviceMode->Data();
				TRACE_ALWAYS("Current device mode:%d\n", value);
				report->DoneProcessing();
				deviceMode->SetData(0);
				result = report->SendReport();

				if (result != B_OK)
					TRACE_ALWAYS("Failed to set trackpad mode\n");
			}
		}

		// A Windows Precision Touchpad reports contacts and the button only
		// while its surface and button switches are on. They can be off
		// after a reset, as on the Goodix touchpad 27c6:01e0.
		HIDReportItem *surfaceSwitch = report->FindItem(
			B_HID_USAGE_PAGE_DIGITIZER, B_HID_UID_DIG_SURFACE_SWITCH);
		HIDReportItem *buttonSwitch = report->FindItem(
			B_HID_USAGE_PAGE_DIGITIZER, B_HID_UID_DIG_BUTTON_SWITCH);

		if ((surfaceSwitch != NULL || buttonSwitch != NULL)
			&& _FetchFeatureReport(report) == B_OK) {
			report->DoneProcessing();
			if (surfaceSwitch != NULL)
				surfaceSwitch->SetData(1);
			if (buttonSwitch != NULL)
				buttonSwitch->SetData(1);
			if (report->SendReport() != B_OK)
				TRACE_ALWAYS("Failed to turn the surface and button on\n");
		}

		// we do nothing with this value other than debugging
		// perhaps we can get rid of this in a future patch
		HIDReportItem *latencyMode = report->FindItem(B_HID_USAGE_PAGE_DIGITIZER,
			B_HID_UID_DIG_LATENCY_MODE);

		if (latencyMode) {
			status_t result = MaybeScheduleTransfer(report);
			if (result != B_OK)
				continue;

			if (latencyMode->Extract() == B_OK) {
				uint32 value = latencyMode->Data();
				TRACE_ALWAYS("Current latency mode:%d\n", value);
				report->DoneProcessing();
			}
		}

		// Some trackpads expects this blob to be fetched before running
		// https://learn.microsoft.com/en-us/windows-hardware/design/component-guidelines/touchpad-windows-precision-touchpad-collection#device-certification-status-feature-report
		// https://patchwork.kernel.org/project/linux-input/patch/1457344958-9987-1-git-send-email-benjamin.tissoires@redhat.com/
		HIDReportItem *win8Blob = report->FindItem(B_HID_USAGE_PAGE_MICROSOFT,
			HID_USAGE_MICROSOFT_THQA_CERTIFICATE);

		if (win8Blob != NULL) {

			status_t result = MaybeScheduleTransfer(report);

			if (result != B_OK)
				continue;

			report->DoneProcessing();
			TRACE_ALWAYS("Fetched a Win8 trackpad blob\n");
		}
	}

	if (fInputReady != NULL) {
		// With an input ready line, a thread reads each report as soon as
		// the device has it, and the handlers wait for it with their own
		// timeouts: movement_maker needs them to end a tap.
		fInputThread = spawn_kernel_thread(_InputThread, "i2c_hid input",
			B_REAL_TIME_DISPLAY_PRIORITY, this);
		if (fInputThread >= 0)
			resume_thread(fInputThread);
	} else {
		TRACE_ALWAYS("no input ready line, reading input reports at most "
			"every %" B_PRIdBIGTIME " ms\n", kBlindReadInterval / 1000);
	}

	ProtocolHandler::AddHandlers(*this, fProtocolHandlerList,
		fProtocolHandlerCount);
	fStatus = B_OK;
}


HIDDevice::~HIDDevice()
{
	ProtocolHandler *handler = fProtocolHandlerList;
	while (handler != NULL) {
		ProtocolHandler *next = handler->NextHandler();
		delete handler;
		handler = next;
	}

	if (fInputThread >= 0) {
		atomic_set(&fStopInput, 1);
		status_t result;
		wait_for_thread(fInputThread, &result);
	}

	free(fTransferBuffer);
	delete fInputReady;
}


status_t
HIDDevice::Open(ProtocolHandler *handler, uint32 flags)
{
	if (atomic_add(&fOpenCount, 1) == 0)
		_SetPower(I2C_HID_POWER_ON);

	return B_OK;
}


status_t
HIDDevice::Close(ProtocolHandler *handler)
{
	// A device can be opened through several handlers (a touchpad is both a
	// mouse and a tablet): power it off only when the last one is closed.
	if (atomic_add(&fOpenCount, -1) == 1)
		_SetPower(I2C_HID_POWER_OFF);

	return B_OK;
}


void
HIDDevice::Removed()
{
	fRemoved = true;
}


status_t
HIDDevice::MaybeScheduleTransfer(HIDReport *report)
{
	if (fRemoved)
		return ENODEV;

	if (fInputThread >= 0 && report->Type() == HID_REPORT_TYPE_INPUT) {
		// the input thread reads the reports
		return B_OK;
	}

	if (atomic_get_and_set(&fTransferScheduled, 1) != 0) {
		// someone else already caused a transfer to be scheduled
		return B_OK;
	}

	if (fInputReady != NULL && report->Type() == HID_REPORT_TYPE_INPUT) {
		// Read the input register only when the device has a report ready.
		// Some devices return their last report again otherwise, and a
		// pointer then continues to move after the finger is lifted.
		while (!fInputReady->IsAsserted()) {
			if (fRemoved || atomic_get(&fOpenCount) == 0) {
				atomic_set(&fTransferScheduled, 0);
				return B_DEV_NOT_READY;
			}

			status_t status = snooze_etc(kInputReadyPollInterval,
				B_SYSTEM_TIMEBASE, B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT);
			if (status == B_INTERRUPTED) {
				atomic_set(&fTransferScheduled, 0);
				return status;
			}
		}
	} else if (report->Type() == HID_REPORT_TYPE_INPUT) {
		// Without an input ready line, the input register is read whenever
		// a handler waits for a report. A device that has nothing new
		// returns no report or its last one again, and the handler waits
		// again at once: a touchpad would keep the bus and a CPU busy with
		// reads. Read at most every kBlindReadInterval, as i2c_elan does.
		// The pause is never longer than kBlindReadInterval, whatever
		// fTransferLastschedule holds.
		bigtime_t wait = fTransferLastschedule + kBlindReadInterval
			- system_time();
		if (wait > kBlindReadInterval)
			wait = kBlindReadInterval;
		if (wait > 0) {
			status_t status = snooze_etc(wait, B_SYSTEM_TIMEBASE,
				B_RELATIVE_TIMEOUT | B_CAN_INTERRUPT);
			if (status == B_INTERRUPTED || fRemoved) {
				// Other handlers may wait for the transfer this call took
				// on: wake them, so that they schedule one themselves.
				atomic_set(&fTransferScheduled, 0);
				fParser.SetReport(B_BUSY, NULL, 0);
				return status == B_INTERRUPTED ? status : ENODEV;
			}
		}
		fTransferLastschedule = system_time();
	}

	return _FetchInput();
}


/*!	Reads an input report and hands it to the parser. The caller has set
	fTransferScheduled, which is cleared here.
*/
status_t
HIDDevice::_FetchInput()
{
	// An input report is read without writing the input register first
	// (HID over I2C 1.0, section 6.1.3). Some devices accept the register,
	// others, like the Goodix touchpad 27c6:01e0, then return no report.
	if (fInputReady != NULL)
		fInputReady->BeginRead();
	status_t status = _FetchBuffer(NULL, 0, fTransferBuffer,
		fDescriptor.wMaxInputLength);
	if (fInputReady != NULL)
		fInputReady->EndRead();
	if (status != B_OK) {
		atomic_set(&fTransferScheduled, 0);
		// a failed bus fails each read: log the first ones only
		if (atomic_add(&fFetchErrors, 1) < 10)
			ERROR("failed to fetch HID report: %s\n", strerror(status));
		return status;
	}

	uint16 actualLength = fTransferBuffer[0] | (fTransferBuffer[1] << 8);

	// the length comes from the device, it can't be more than was read
	if (actualLength <= 2 || actualLength == 0xffff)
		actualLength = 0;
	else
		actualLength = min_c(actualLength, fDescriptor.wMaxInputLength) - 2;

	atomic_set(&fTransferScheduled, 0);

	fParser.SetReport(status,
		(uint8*)((addr_t)fTransferBuffer + 2), actualLength);

	return B_OK;
}


/*!	Reads the reports while the device is open, as soon as its input ready
	line says that it has one.
*/
/*static*/ status_t
HIDDevice::_InputThread(void* cookie)
{
	HIDDevice* device = (HIDDevice*)cookie;
	while (atomic_get(&device->fStopInput) == 0 && !device->fRemoved) {
		if (atomic_get(&device->fOpenCount) == 0) {
			snooze(100000);
			continue;
		}
		if (!device->fInputReady->IsAsserted()
			|| atomic_get_and_set(&device->fTransferScheduled, 1) != 0) {
			snooze(kInputReadyPollInterval);
			continue;
		}
		if (device->_FetchInput() != B_OK)
			snooze(10000);
	}
	return B_OK;

}


status_t
HIDDevice::SendReport(HIDReport *report)
{
	uint8 reportType = 0;

	switch (report->Type()) {
		case HID_REPORT_TYPE_INPUT:
			reportType = 1;
			break;

		case HID_REPORT_TYPE_OUTPUT:
			reportType = 2;
			break;

		case HID_REPORT_TYPE_FEATURE:
			reportType = 3;
			break;
	}

	return _WriteReport(reportType, report->ID(), report->CurrentReport(), report->ReportSize());
}


ProtocolHandler *
HIDDevice::ProtocolHandlerAt(uint32 index) const
{
	ProtocolHandler *handler = fProtocolHandlerList;
	while (handler != NULL) {
		if (index == 0)
			return handler;

		handler = handler->NextHandler();
		index--;
	}

	return NULL;
}

// current implementation polls input buffer, maybe in the future
// we can move to something more asynchronous as we already do in usb hid
#if 0
void
HIDDevice::_UnstallCallback(void *cookie, status_t status, void *data,
	size_t actualLength)
{
	HIDDevice *device = (HIDDevice *)cookie;
	if (status != B_OK) {
		TRACE_ALWAYS("Unable to unstall device: %s\n", strerror(status));
	}

	// Now report the original failure, since we're ready to retry
	_TransferCallback(cookie, B_ERROR, device->fTransferBuffer, 0);
}


void
HIDDevice::_TransferCallback(void *cookie, status_t status, void *data,
	size_t actualLength)
{
	HIDDevice *device = (HIDDevice *)cookie;

	atomic_set(&device->fTransferScheduled, 0);
	device->fParser.SetReport(status, device->fTransferBuffer, actualLength);
}
#endif


status_t
HIDDevice::_Reset()
{
	CALLED();
	status_t status = _SetPower(I2C_HID_POWER_ON);
	if (status != B_OK)
		return status;

	snooze(10000);

	uint8 cmd[] = {
		(uint8)(fDescriptor.wCommandRegister & 0xff),
		(uint8)(fDescriptor.wCommandRegister >> 8),
		0,
		I2C_HID_CMD_RESET,
	};

	status = _ExecCommand(I2C_OP_WRITE_STOP, cmd, sizeof(cmd), NULL, 0);
	if (status != B_OK) {
		_SetPower(I2C_HID_POWER_OFF);
		return status;
	}

	snooze(10000);
	return B_OK;
}


/*!	Reads input until the device answers the reset with a report of length 0,
	for at most one second.
*/
void
HIDDevice::_WaitForResetResponse()
{
	for (int tries = 0; tries < 200; tries++) {
		status_t status = _FetchBuffer(NULL, 0, fTransferBuffer,
			fDescriptor.wMaxInputLength);
		if (status == B_OK && fTransferBuffer[0] == 0
			&& fTransferBuffer[1] == 0) {
			return;
		}
		snooze(5000);
	}
	TRACE_ALWAYS("no reset response from the device\n");
}


/*!	Reads a feature report with GET_REPORT, into the report's items.
*/
status_t
HIDDevice::_FetchFeatureReport(HIDReport* report)
{
	// _FetchReport() reads into the transfer buffer: the length field, the
	// report ID (two bytes for IDs 15 and up), and the report.
	if (report->ReportSize() + 4 > (size_t)fDescriptor.wMaxInputLength)
		return B_BUFFER_OVERFLOW;

	// 3 is the feature report type of the GET_REPORT command, as in
	// SendReport(); HID_REPORT_TYPE_FEATURE is a different value.
	return _FetchReport(3, report->ID(), report->ReportSize());
}


status_t
HIDDevice::_SetPower(uint8 power)
{
	CALLED();
	uint8 cmd[] = {
		(uint8)(fDescriptor.wCommandRegister & 0xff),
		(uint8)(fDescriptor.wCommandRegister >> 8),
		power,
		I2C_HID_CMD_SET_POWER
	};

	return _ExecCommand(I2C_OP_WRITE_STOP, cmd, sizeof(cmd), NULL, 0);
}


status_t
HIDDevice::_WriteReport(uint8 type, uint8 id, void *data, size_t reportSize)
{
	uint8 reportId = id > 15 ? 15 : id;
	size_t cmdLength = 6;
	uint8 cmd[] = {
		(uint8)(fDescriptor.wCommandRegister & 0xff),
		(uint8)(fDescriptor.wCommandRegister >> 8),
		(uint8)(reportId | (type << 4)),
		I2C_HID_CMD_SET_REPORT,
		0, 0, 0,
	};

	int dataOffset = 4;
	int reportIdLength = 1;
	if (reportId == 15) {
		cmd[dataOffset++] = id;
		cmdLength++;
		reportIdLength++;
	}

	cmd[dataOffset++] = fDescriptor.wDataRegister & 0xff;
	cmd[dataOffset++] = fDescriptor.wDataRegister >> 8;

	size_t bufferLength = reportSize + 1 + 2;
	if (bufferLength > 0xffff)
		return B_BAD_VALUE;

	// Use a buffer of our own: the transfer buffer may be smaller than an
	// output or feature report, and is used concurrently for input.
	uint8 *buffer = (uint8 *)malloc(bufferLength);
	if (buffer == NULL)
		return B_NO_MEMORY;

	buffer[0] = bufferLength & 0x00ff;
	buffer[1] = (bufferLength & 0xff00) >> 8;
	buffer[2] = id;

	memcpy(buffer + 3, data, reportSize);

	status_t status = _ExecCommand(I2C_OP_WRITE_STOP, cmd, cmdLength,
		buffer, bufferLength);

	free(buffer);
	return status;
}


status_t
HIDDevice::_FetchReport(uint8 type, uint8 id, size_t reportSize)
{
	uint8 reportId = id > 15 ? 15 : id;
	size_t cmdLength = 6;
	uint8 cmd[] = {
		(uint8)(fDescriptor.wCommandRegister & 0xff),
		(uint8)(fDescriptor.wCommandRegister >> 8),
		(uint8)(reportId | (type << 4)),
		I2C_HID_CMD_GET_REPORT,
		0, 0, 0,
	};

	int dataOffset = 4;
	int reportIdLength = 1;
	if (reportId == 15) {
		cmd[dataOffset++] = id;
		cmdLength++;
		reportIdLength++;
	}
	cmd[dataOffset++] = fDescriptor.wDataRegister & 0xff;
	cmd[dataOffset++] = fDescriptor.wDataRegister >> 8;

	size_t bufferLength = reportSize + reportIdLength + 2;
	if (bufferLength > fTransferBufferSize)
		return B_BAD_VALUE;

	status_t status = _FetchBuffer(cmd, cmdLength, fTransferBuffer,
		bufferLength);
	if (status != B_OK) {
		atomic_set(&fTransferScheduled, 0);
		return status;
	}

	uint16 actualLength = fTransferBuffer[0] | (fTransferBuffer[1] << 8);
	TRACE("_FetchReport %" B_PRIuSIZE " %" B_PRIu16 "\n", reportSize,
		actualLength);
	if (actualLength <= 2 || actualLength == 0xffff || bufferLength == 0)
		actualLength = 0;
	else
		actualLength = min_c(actualLength, bufferLength) - 2;

	atomic_set(&fTransferScheduled, 0);

	fParser.SetReport(status,
		(uint8*)((addr_t)fTransferBuffer + 2), actualLength);
	return B_OK;
}


status_t
HIDDevice::_FetchBuffer(uint8* cmd, size_t cmdLength, void* buffer,
	size_t bufferLength)
{
	return _ExecCommand(I2C_OP_READ_STOP, cmd, cmdLength,
		buffer, bufferLength);
}


status_t
HIDDevice::_ExecCommand(i2c_op op, uint8* cmd, size_t cmdLength, void* buffer,
	size_t bufferLength)
{
	status_t status = fI2C->acquire_bus(fI2CCookie);
	if (status != B_OK)
		return status;
	status = fI2C->exec_command(fI2CCookie, op, cmd, cmdLength, buffer, bufferLength);
	fI2C->release_bus(fI2CCookie);
	return status;
}
