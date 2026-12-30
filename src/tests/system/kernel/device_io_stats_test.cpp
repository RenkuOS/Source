/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

// Checks B_GET_DEVICE_IO_STATS on the boot disk: reads through the raw
// device and through the boot partition, and a written file, all show up
// in the disk's counters, and a too small buffer is refused.


#include <Drivers.h>
#include <fs_info.h>

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static int sFailures = 0;
static const size_t kChunk = 1024 * 1024;


static void
report(bool ok, const char* text)
{
	printf("%s: %s\n", ok ? "PASS" : "FAIL", text);
	if (!ok)
		sFailures++;
}


static bool
get_stats(int fd, device_io_stats& stats)
{
	return ioctl(fd, B_GET_DEVICE_IO_STATS, &stats, sizeof(stats)) == 0;
}


int
main()
{
	fs_info info;
	if (fs_stat_dev(dev_for_path("/boot"), &info) != 0) {
		printf("FAIL: can't find the boot volume's device\n");
		return 1;
	}

	// the boot partition, e.g. /dev/disk/scsi/0/0/0/0_1, and its disk
	char raw[B_PATH_NAME_LENGTH];
	strlcpy(raw, info.device_name, sizeof(raw));
	char* slash = strrchr(raw, '/');
	if (slash == NULL) {
		printf("FAIL: unexpected device name %s\n", info.device_name);
		return 1;
	}
	strlcpy(slash + 1, "raw", sizeof(raw) - (slash + 1 - raw));
	printf("disk %s, partition %s\n", raw, info.device_name);

	int rawFD = open(raw, O_RDONLY);
	int partitionFD = open(info.device_name, O_RDONLY);
	char* buffer = (char*)malloc(kChunk);
	if (rawFD < 0 || partitionFD < 0 || buffer == NULL) {
		printf("FAIL: can't open the disk: %s\n", strerror(errno));
		return 1;
	}

	device_io_stats before, after, viaPartition;

	// 1. the ioctl works on the disk and on its partition, which reports
	// its disk's totals
	bool ok = get_stats(rawFD, before) && get_stats(partitionFD, viaPartition)
		&& viaPartition.bytes_read >= before.bytes_read
		&& viaPartition.read_count >= before.read_count;
	report(ok, "1. a disk and its partition answer B_GET_DEVICE_IO_STATS");

	// 2. reading the raw device counts
	get_stats(rawFD, before);
	ssize_t bytesRead = read_pos(rawFD, 0, buffer, kChunk);
	ok = bytesRead == (ssize_t)kChunk && get_stats(rawFD, after)
		&& after.bytes_read - before.bytes_read >= kChunk
		&& after.read_count > before.read_count;
	printf("   read %zd bytes, counter +%llu\n", bytesRead,
		(unsigned long long)(after.bytes_read - before.bytes_read));
	report(ok, "2. reading the disk counts as read bytes");

	// 3. reading the partition counts on its disk
	get_stats(rawFD, before);
	bytesRead = read_pos(partitionFD, 4 * kChunk, buffer, kChunk);
	ok = bytesRead == (ssize_t)kChunk && get_stats(rawFD, after)
		&& after.bytes_read - before.bytes_read >= kChunk;
	printf("   read %zd bytes, counter +%llu\n", bytesRead,
		(unsigned long long)(after.bytes_read - before.bytes_read));
	report(ok, "3. reading a partition counts on its disk");

	// 4. a file written and synced reaches the disk as written bytes
	const char* path = "/boot/system/cache/tmp/device_io_stats_test.data";
	int fileFD = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	get_stats(rawFD, before);
	memset(buffer, 0x5a, kChunk);
	bool written = fileFD >= 0;
	for (int i = 0; i < 4 && written; i++)
		written = write(fileFD, buffer, kChunk) == (ssize_t)kChunk;
	written = written && fsync(fileFD) == 0;
	ok = written && get_stats(rawFD, after)
		&& after.bytes_written - before.bytes_written >= 4 * kChunk
		&& after.write_count > before.write_count;
	printf("   wrote 4 MiB, counter +%llu\n",
		(unsigned long long)(after.bytes_written - before.bytes_written));
	report(ok, "4. a synced file counts as written bytes");
	if (fileFD >= 0)
		close(fileFD);
	unlink(path);

	// 5. a buffer too small for the answer is refused
	uint64 small = 0;
	ok = ioctl(rawFD, B_GET_DEVICE_IO_STATS, &small, sizeof(small)) != 0
		&& errno == B_BAD_VALUE;
	report(ok, "5. a too small buffer is refused");

	close(rawFD);
	close(partitionFD);
	free(buffer);

	if (sFailures != 0) {
		printf("device I/O stats checks FAILED\n");
		return 1;
	}
	printf("all device I/O stats checks passed\n");
	return 0;
}
