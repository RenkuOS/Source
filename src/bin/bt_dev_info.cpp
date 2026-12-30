/*
 * Copyright 2008 Oliver Ruiz Dorantes, oliver.ruiz.dorantes_at_gmail.com
 * All rights reserved. Distributed under the terms of the MIT License.
 */


#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include <bluetooth/LocalDevice.h>
#include <bluetooth/bdaddrUtils.h>


static void
DumpInfo(LocalDevice* device)
{
	printf("[LocalDevice %" B_PRId32 "] %s\t%s\n", device->ID(),
		(device->GetFriendlyName()).String(),
		bdaddrUtils::ToString(device->GetBluetoothAddress()).String());

	BString classString;
	DeviceClass cod = device->GetDeviceClass();

	cod.GetServiceClass(classString);
	classString << " |";
	cod.GetMajorDeviceClass(classString);
	classString << " |";
	cod.GetMinorDeviceClass(classString);
	printf("\t\t%s\n", classString.String());
}


static int
LocalDeviceError()
{
	fprintf(stderr, "No Device/s found\n");
	return EXIT_FAILURE;
}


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


int
main(int argc, char* argv[])
{
	if (argc == 2) {
		// device specified
		hci_id hid;
		if (!ParseDeviceId(argv[1], &hid)) {
			fprintf(stderr, "Usage: bt_dev_info [device]\n");
			return EXIT_FAILURE;
		}

		LocalDevice* ld = LocalDevice::GetLocalDevice(hid);
		if (ld == NULL)
			return LocalDeviceError();

		DumpInfo(ld);
		return EXIT_SUCCESS;
	} else if (argc == 1) {
		// show all devices
		uint32 count = LocalDevice::GetLocalDeviceCount();
		printf("Listing %" B_PRIu32 " Bluetooth Local Devices ...\n", count);

		for (uint32 index = 0; index < count; index++) {
			LocalDevice* ld = LocalDevice::GetLocalDevice();
			if (ld == NULL)
				return LocalDeviceError();
			DumpInfo(ld);
		}

		return EXIT_SUCCESS;
	} else {
		fprintf(stderr, "Usage: bt_dev_info [device]\n");
		return EXIT_FAILURE;
	}
}
