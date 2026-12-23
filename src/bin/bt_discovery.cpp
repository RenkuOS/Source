/*
 * Copyright 2008 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include <errno.h>
#include <new>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <OS.h>

#include <bluetooth/bdaddrUtils.h>
#include <bluetooth/bluetooth_error.h>
#include <bluetooth/LocalDevice.h>

#include <bluetooth/DeviceClass.h>
#include <bluetooth/DiscoveryAgent.h>
#include <bluetooth/DiscoveryListener.h>


static const bigtime_t kInquiryWaitTimeout = 70 * 1000000LL;


class SimpleDiscoveryListener : public DiscoveryListener {
public:
	SimpleDiscoveryListener()
		:
		DiscoveryListener(),
		fDoneSem(create_sem(0, "bt_discovery_done")),
		fNotified(0),
		fInquiryResult(BT_INQUIRY_ERROR)
	{
	}

	virtual ~SimpleDiscoveryListener()
	{
		if (fDoneSem >= 0)
			delete_sem(fDoneSem);
	}

	status_t InitCheck() const
	{
		return fDoneSem >= 0 ? B_OK : fDoneSem;
	}

	status_t WaitForCompletion(bigtime_t timeout, int32* outResult)
	{
		if (fDoneSem < 0)
			return fDoneSem;

		status_t status;
		do {
			status = acquire_sem_etc(fDoneSem, 1, B_RELATIVE_TIMEOUT, timeout);
		} while (status == B_INTERRUPTED);

		if (status != B_OK)
			return status;

		*outResult = atomic_get(&fInquiryResult);
		return B_OK;
	}

	virtual void DeviceDiscovered(RemoteDevice* btDevice, DeviceClass cod)
	{
		BString classString;

		printf("\t%s: Device %s discovered.\n", __FUNCTION__,
			bdaddrUtils::ToString(btDevice->GetBluetoothAddress()).String());

		cod.GetServiceClass(classString);
		classString << " |";
		cod.GetMajorDeviceClass(classString);
		classString << " |";
		cod.GetMinorDeviceClass(classString);

		printf("\t\t%s\n", classString.String());
		fflush(stdout);
	}

	virtual void InquiryResponse(int discType)
	{
		printf("\t%s: Inquiry process has finished (status %d)...\n",
			__FUNCTION__, discType);
		fflush(stdout);
		_SignalDone(discType);
	}

	virtual void InquiryStarted(status_t status)
	{
		printf("\t%s: Inquiry process has started (status %" B_PRId32 ")...\n",
			__FUNCTION__, status);
		fflush(stdout);
		if (status != BT_OK)
			_SignalDone(BT_INQUIRY_ERROR);
	}

private:
	void _SignalDone(int32 result)
	{
		if (atomic_test_and_set(&fNotified, 1, 0) == 0) {
			atomic_set(&fInquiryResult, result);
			if (fDoneSem >= 0)
				release_sem(fDoneSem);
		}
	}

	sem_id	fDoneSem;
	int32	fNotified;
	int32	fInquiryResult;
};


static bool
ParseDeviceId(const char* arg, hci_id* outId)
{
	if (arg == NULL || arg[0] == '\0')
		return false;

	errno = 0;
	char* end = NULL;
	long value = strtol(arg, &end, 0);
	if (errno != 0 || end == arg || *end != '\0' || value < 0
		|| value > INT32_MAX) {
		return false;
	}

	*outId = static_cast<hci_id>(value);
	return true;
}


static void
DumpInfo(LocalDevice* device)
{
	DiscoveryAgent* dAgent = device->GetDiscoveryAgent();
	if (dAgent == NULL) {
		printf("DiscoveryAgent could not be located\n");
		return;
	}

	printf("Discovering for [LocalDevice %" B_PRId32 "] %s\t%s\n\n",
		device->ID(), (device->GetFriendlyName()).String(),
		bdaddrUtils::ToString(device->GetBluetoothAddress()).String());
	fflush(stdout);

	SimpleDiscoveryListener* dListener
		= new(std::nothrow) SimpleDiscoveryListener();
	if (dListener == NULL) {
		fprintf(stderr, "Failed to allocate discovery listener\n");
		return;
	}

	if (dListener->InitCheck() != B_OK) {
		fprintf(stderr, "Failed to initialize discovery listener\n");
		if (dListener->Lock())
			dListener->Quit();
		return;
	}

	if (dAgent->StartInquiry(BT_GIAC, dListener) != B_OK) {
		fprintf(stderr, "StartInquiry failed\n");
		if (dListener->Lock())
			dListener->Quit();
		return;
	}

	int32 discType = BT_INQUIRY_ERROR;
	status_t waitStatus = dListener->WaitForCompletion(kInquiryWaitTimeout,
		&discType);
	if (waitStatus != B_OK) {
		fprintf(stderr, "Inquiry timed out waiting for completion\n");
		dAgent->CancelInquiry(dListener);
	}

	Bluetooth::RemoteDevicesList devices = dAgent->RetrieveDevices(0);
	if (waitStatus == B_OK && discType == BT_INQUIRY_COMPLETED) {
		printf("Retrieving names ...\n");
		fflush(stdout);

		for (int32 index = 0; index < devices.CountItems(); index++) {
			RemoteDevice* rDevice = devices.ItemAt(index);
			if (rDevice == NULL)
				continue;
			printf("\t%s \t@ %s ...\n", rDevice->GetFriendlyName(true).String(),
				bdaddrUtils::ToString(rDevice->GetBluetoothAddress()).String());
			fflush(stdout);
		}
	}

	if (dListener->Lock())
		dListener->Quit();

	for (int32 index = 0; index < devices.CountItems(); index++)
		delete devices.ItemAt(index);
}


static int
LocalDeviceError()
{
	fprintf(stderr, "No Device/s found\n");
	return EXIT_FAILURE;
}


int
main(int argc, char* argv[])
{
	if (argc == 2) {
		// device specified
		hci_id hid;
		if (!ParseDeviceId(argv[1], &hid)) {
			fprintf(stderr, "Usage: bt_discovery [device]\n");
			return EXIT_FAILURE;
		}

		LocalDevice* device = LocalDevice::GetLocalDevice(hid);
		if (device == NULL)
			return LocalDeviceError();

		DumpInfo(device);
		return EXIT_SUCCESS;
	} else if (argc == 1) {
		// show all devices
		uint32 count = LocalDevice::GetLocalDeviceCount();
		printf("Performing discovery for %" B_PRIu32
			" Bluetooth Local Devices ...\n", count);

		for (uint32 index = 0; index < count; index++) {
			LocalDevice* device = LocalDevice::GetLocalDevice();
			if (device == NULL) {
				LocalDeviceError();
				continue;
			}
			DumpInfo(device);
		}

		return EXIT_SUCCESS;
	} else {
		fprintf(stderr, "Usage: bt_discovery [device]\n");
		return EXIT_FAILURE;
	}
}
