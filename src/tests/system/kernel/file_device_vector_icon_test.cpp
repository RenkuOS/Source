/*
 * Copyright 2027, RenkuOS Contributors. All rights reserved.
 * SPDX-License-Identifier: MIT
 */


#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <Drivers.h>
#include <OS.h>

#include <syscalls.h>


static const uintptr_t kKernelTestAddress
#if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv)
	= (uintptr_t)0xffffffff80000000ULL;
#else
	= (uintptr_t)0x80000000UL;
#endif


int
main()
{
	char tempPath[] = "/tmp/file_device_icon_test_XXXXXX";
	int tempFd = mkstemp(tempPath);
	if (tempFd < 0) {
		perror("mkstemp");
		return 1;
	}

	if (ftruncate(tempFd, 64 * 1024) != 0) {
		perror("ftruncate");
		close(tempFd);
		unlink(tempPath);
		return 1;
	}
	close(tempFd);

	partition_id deviceID = _kern_register_file_device(tempPath);
	if (deviceID < 0) {
		fprintf(stderr, "_kern_register_file_device failed: %s\n",
			strerror(deviceID));
		unlink(tempPath);
		return 1;
	}

	char devPath[B_PATH_NAME_LENGTH];
	snprintf(devPath, sizeof(devPath),
		"/dev/disk/virtual/files/%" B_PRId32 "/raw", deviceID);

	int devFd = open(devPath, O_RDONLY);
	if (devFd < 0) {
		perror("open file device");
		_kern_unregister_file_device(deviceID, NULL);
		unlink(tempPath);
		return 1;
	}

	int exitCode = 0;

	// 1. Kernel address in iconData.icon_data must be rejected with EFAULT.
	device_icon badIcon;
	badIcon.icon_size = 4096;
	badIcon.icon_data = (void*)kKernelTestAddress;
	errno = 0;
	if (ioctl(devFd, B_GET_VECTOR_ICON, &badIcon, sizeof(badIcon)) == 0
		|| errno != B_BAD_ADDRESS) {
		fprintf(stderr,
			"FAIL: kernel icon_data was not rejected with B_BAD_ADDRESS "
			"(errno=%d: %s)\n", errno, strerror(errno));
		exitCode = 1;
	}

	// 2. NULL icon_data with non-zero icon_size must be rejected.
	device_icon nullIcon;
	nullIcon.icon_size = 4096;
	nullIcon.icon_data = NULL;
	errno = 0;
	if (ioctl(devFd, B_GET_VECTOR_ICON, &nullIcon, sizeof(nullIcon)) == 0
		|| errno != B_BAD_ADDRESS) {
		fprintf(stderr,
			"FAIL: NULL icon_data was not rejected with B_BAD_ADDRESS "
			"(errno=%d: %s)\n", errno, strerror(errno));
		exitCode = 1;
	}

	// 3. Size query (icon_size == 0) must succeed and return icon size > 0.
	device_icon sizeQuery;
	sizeQuery.icon_size = 0;
	sizeQuery.icon_data = NULL;
	if (ioctl(devFd, B_GET_VECTOR_ICON, &sizeQuery, sizeof(sizeQuery)) != 0
		|| sizeQuery.icon_size <= 0) {
		fprintf(stderr, "FAIL: size query failed (size=%" B_PRId32
			", errno=%d)\n", sizeQuery.icon_size, errno);
		exitCode = 1;
	}

	// 4. Valid user buffer must succeed and copy HVIF magic ("ncif").
	uint8 iconBuffer[4096];
	memset(iconBuffer, 0, sizeof(iconBuffer));
	device_icon goodIcon;
	goodIcon.icon_size = sizeof(iconBuffer);
	goodIcon.icon_data = iconBuffer;
	if (ioctl(devFd, B_GET_VECTOR_ICON, &goodIcon, sizeof(goodIcon)) != 0
		|| goodIcon.icon_size != sizeQuery.icon_size
		|| memcmp(iconBuffer, "ncif", 4) != 0) {
		fprintf(stderr, "FAIL: valid B_GET_VECTOR_ICON failed\n");
		exitCode = 1;
	}

	close(devFd);
	_kern_unregister_file_device(deviceID, NULL);
	unlink(tempPath);

	if (exitCode == 0)
		printf("PASS: file_device_vector_icon_test\n");
	return exitCode;
}
