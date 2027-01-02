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
#include <unistd.h>

#include <OS.h>

#include <ddm_userland_interface_defs.h>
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
	char tempPath[] = "/tmp/ddm_user_addr_test_XXXXXX";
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

	int exitCode = 0;

	// 1. Kernel address for _neededSize must fail with B_BAD_ADDRESS (cleanup
	// switches _neededSize to copy_to_user_value() + is_user_address_range();
	// copy_ref_var_to_user() already checked IS_USER_ADDRESS()).
	status_t status = _kern_get_disk_device_data(deviceID, true, NULL, 0,
		(size_t*)kKernelTestAddress);
	if (status != B_BAD_ADDRESS) {
		fprintf(stderr,
			"FAIL: kernel _neededSize returned %s (expected B_BAD_ADDRESS)\n",
			strerror(status));
		exitCode = 1;
	}

	// 2. Valid _neededSize query must return B_BUFFER_OVERFLOW and size > 0.
	size_t neededSize = 0;
	status = _kern_get_disk_device_data(deviceID, true, NULL, 0, &neededSize);
	if (status != B_BUFFER_OVERFLOW || neededSize == 0) {
		fprintf(stderr, "FAIL: size query returned %s (neededSize=%zu)\n",
			strerror(status), neededSize);
		exitCode = 1;
	}

	// 3. Kernel address for buffer must fail with B_BAD_ADDRESS.
	if (neededSize > 0) {
		status = _kern_get_disk_device_data(deviceID, true,
			(user_disk_device_data*)kKernelTestAddress, neededSize,
			&neededSize);
		if (status != B_BAD_ADDRESS) {
			fprintf(stderr,
				"FAIL: kernel buffer returned %s "
				"(expected B_BAD_ADDRESS)\n",
				strerror(status));
			exitCode = 1;
		}
	}

	// 4. Valid user buffer must succeed with B_OK.
	if (neededSize > 0) {
		user_disk_device_data* buffer
			= (user_disk_device_data*)malloc(neededSize);
		if (buffer == NULL) {
			fprintf(stderr, "FAIL: malloc(%zu) failed\n", neededSize);
			exitCode = 1;
		} else {
			status = _kern_get_disk_device_data(deviceID, true, buffer,
				neededSize, &neededSize);
			if (status != B_OK) {
				fprintf(stderr,
					"FAIL: valid get_disk_device_data failed: %s\n",
					strerror(status));
				exitCode = 1;
			}
			free(buffer);
		}
	}

	_kern_unregister_file_device(deviceID, NULL);
	unlink(tempPath);

	if (exitCode == 0)
		printf("PASS: ddm_user_address_test\n");
	return exitCode;
}
