/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */

/*
 * mmap_cut_wired_test: stress test for RenkuOS/Source#836.
 *
 * Reader threads read() large chunks from a raw disk device straight into
 * buffers near the end of one big anonymous area. A raw device read is an
 * IORequest on the user buffer, so the I/O scheduler wires it
 * (lock_memory_etc()) for the lifetime of the I/O. Meanwhile the main thread
 * munmap()s single pages in the middle of the same area, below the buffers,
 * which splits the area each time. cut_area() used to unmap everything from
 * the cut to the end of the area (including the wired buffers) and leave the
 * wired ranges on the first area; this panicked within seconds with
 * "get_memory_map() called on unmapped memory", "unlock_memory_etc(): Failed
 * to unwire page" or "VMArea::Unwire(...): no such range".
 *
 * usage: mmap_cut_wired_test [seconds [raw-device|- [read-pause-us
 *	[hold-after-s [mutex-threads]]]]]
 *   seconds defaults to 600; the device ("-" or none) defaults to the first
 *   /dev/disk/.../raw that can be opened and read. read-pause-us (default 0)
 *   makes each reader pause after every read. When one munmap() stays
 *   blocked for hold-after-s seconds (default 30, 0 = never), the readers
 *   stop reading until it returns, to tell starvation from a lost wakeup.
 *   mutex-threads (default 0) threads contend on a process-shared pthread
 *   mutex in the tail of the area (a page below the read buffers), whose
 *   page the kernel wires with vm_wire_page() while they wait or unblock.
 */

#include <OS.h>
#include <Drivers.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>


#define AREA_SIZE		(64 * 1024 * 1024)
#define CHUNK_SIZE		(4 * 1024 * 1024)
#define READERS			2
#define CUT_STEP		(64 * 1024)
#define CUT_LIMIT		(AREA_SIZE - READERS * CHUNK_SIZE - CUT_STEP)


static int sDevice = -1;
static off_t sDeviceSize;
static uint8_t* sArea;
static volatile int sRunning;
static volatile int64_t sReads;
static volatile int64_t sReadErrors;
static volatile int64_t sRounds;
static volatile int64_t sCuts;
static volatile int64_t sCutErrors;
static volatile bigtime_t sUnmapSince;
	// when the current munmap() started, 0 outside of munmap()
static volatile int sDone;
static bigtime_t sReadPause;
	// pause after each read, so that munmap() can find no I/O in flight
static volatile int sHold;
	// set by the reporter when a munmap() has been blocked for too long:
	// readers stop issuing reads until it returns
static int sHoldAfter = 30;
	// seconds
static volatile bigtime_t sMaxUnmap;
static volatile int64_t sSlowUnmaps;
	// munmap() calls that took longer than 1 s

// Process-shared mutex mode: the mutex lives in the tail of the area, a page
// below the read buffers. Waiting on and unblocking a process-shared mutex
// makes the kernel wire its page (vm_wire_page()) for the syscall.
static int sMutexThreads;
static pthread_mutex_t* sMutex;
static volatile int64_t* sMutexCounter;
	// next to the mutex, only changed with it held
static volatile int64_t sMutexLocks;
static volatile int64_t sMutexWaits;
static volatile int64_t sMutexErrors;
	// failed lock/unlock calls, or two holders at once
static int32 sMutexHolders;


static void
report(const char* format, ...)
{
	char line[512];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);

	fputs(line, stdout);
	fflush(stdout);

	int fd = open("/dev/dprintf", O_WRONLY);
	if (fd >= 0) {
		write(fd, line, strlen(line));
		close(fd);
	}
}


static int
try_device(const char* path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;

	off_t size = 0;
	if (ioctl(fd, B_GET_DEVICE_SIZE, &size, sizeof(size)) != 0 || size == 0)
		size = lseek(fd, 0, SEEK_END);
	if (size < (off_t)CHUNK_SIZE * 4) {
		close(fd);
		return -1;
	}

	char probe[512];
	if (pread(fd, probe, sizeof(probe), 0) != (ssize_t)sizeof(probe)) {
		close(fd);
		return -1;
	}

	sDeviceSize = size;
	return fd;
}


static int
find_raw_device(const char* dir, char* found, size_t foundSize)
{
	DIR* d = opendir(dir);
	if (d == NULL)
		return -1;

	struct dirent* entry;
	int fd = -1;
	while (fd < 0 && (entry = readdir(d)) != NULL) {
		if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
			continue;

		char path[PATH_MAX];
		snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name);
		struct stat st;
		if (stat(path, &st) != 0)
			continue;

		if (S_ISDIR(st.st_mode)) {
			fd = find_raw_device(path, found, foundSize);
		} else if (strcmp(entry->d_name, "raw") == 0) {
			fd = try_device(path);
			if (fd >= 0)
				strlcpy(found, path, foundSize);
		}
	}
	closedir(d);
	return fd;
}


static void*
reader(void* _index)
{
	int index = (int)(intptr_t)_index;
	uint8_t* buffer = sArea + AREA_SIZE - (index + 1) * CHUNK_SIZE;
	uint64_t seed = (uint64_t)system_time() ^ ((uint64_t)index << 32);
	off_t blocks = (sDeviceSize - CHUNK_SIZE) / 4096;

	while (sRunning) {
		if (sHold) {
			snooze(1000);
			continue;
		}
		seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
		off_t offset = (off_t)((seed >> 16) % blocks) * 4096;
		ssize_t bytes = pread(sDevice, buffer, CHUNK_SIZE, offset);
		if (bytes == CHUNK_SIZE)
			atomic_add64((int64*)&sReads, 1);
		else
			atomic_add64((int64*)&sReadErrors, 1);
		if (sReadPause > 0)
			snooze(sReadPause);
	}
	return NULL;
}


static void*
mutex_locker(void* _unused)
{
	int64_t locks = 0;
	while (sRunning) {
		// a failed trylock means pthread_mutex_lock() has to wait in the
		// kernel (the mutex's page wired)
		int locked = pthread_mutex_trylock(sMutex);
		if (locked == EBUSY) {
			atomic_add64((int64*)&sMutexWaits, 1);
			locked = pthread_mutex_lock(sMutex);
		}
		if (locked != 0) {
			atomic_add64((int64*)&sMutexErrors, 1);
			continue;
		}
		if (atomic_add(&sMutexHolders, 1) != 0)
			atomic_add64((int64*)&sMutexErrors, 1);
		(*sMutexCounter)++;
		bigtime_t until = system_time() + 20;
		while (system_time() < until)
			;
		atomic_add(&sMutexHolders, -1);
		if (pthread_mutex_unlock(sMutex) != 0)
			atomic_add64((int64*)&sMutexErrors, 1);
		locks++;
		atomic_add64((int64*)&sMutexLocks, 1);
	}
	return (void*)(intptr_t)locks;
}


static void*
reporter(void* _start)
{
	bigtime_t start = *(bigtime_t*)_start;
	bigtime_t holdStart = 0;
	int64_t holdCuts = 0;
	while (!sDone) {
		snooze(holdStart != 0 ? 100000 : 5000000);
		if (holdStart != 0) {
			// waiting for the blocked munmap() to return with readers idle
			bigtime_t now = system_time();
			if (sCuts + sCutErrors != holdCuts) {
				report("mmap_cut_wired_test: munmap() returned %lld ms after readers "
					"were held\n", (long long)((now - holdStart) / 1000));
				holdStart = 0;
				sHold = 0;
			} else if (now - holdStart > 30000000) {
				report("mmap_cut_wired_test: munmap() still blocked 30 s after readers "
					"were held (no I/O in flight)\n");
				holdStart = system_time();
			}
			continue;
		}
		if (sDone)
			break;
		bigtime_t now = system_time();
		bigtime_t since = sUnmapSince;
		report("mmap_cut_wired_test: %lld s: %lld rounds, %lld cuts (%lld failed), "
			"%lld reads (%lld failed), in munmap() for %lld ms, max munmap() "
			"%lld ms, %lld over 1 s, %lld mutex locks (%lld waited, %lld errors)\n",
			(long long)((now - start) / 1000000), (long long)sRounds,
			(long long)sCuts, (long long)sCutErrors, (long long)sReads,
			(long long)sReadErrors,
			since != 0 ? (long long)((now - since) / 1000) : 0LL,
			(long long)(sMaxUnmap / 1000), (long long)sSlowUnmaps,
			(long long)sMutexLocks, (long long)sMutexWaits,
			(long long)sMutexErrors);
		if (sHoldAfter > 0 && since != 0
			&& now - since > (bigtime_t)sHoldAfter * 1000000) {
			report("mmap_cut_wired_test: munmap() blocked for %d s, holding readers\n",
				sHoldAfter);
			holdCuts = sCuts + sCutErrors;
			holdStart = system_time();
			sHold = 1;
		}
	}
	return NULL;
}


int
main(int argc, char** argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 600;
	char devicePath[PATH_MAX] = "";

	if (argc > 3)
		sReadPause = atoll(argv[3]);
	if (argc > 4)
		sHoldAfter = atoi(argv[4]);
	if (argc > 5)
		sMutexThreads = atoi(argv[5]);
	if (sMutexThreads > 16)
		sMutexThreads = 16;

	if (argc > 2 && strcmp(argv[2], "-") != 0) {
		strlcpy(devicePath, argv[2], sizeof(devicePath));
		sDevice = try_device(devicePath);
	} else
		sDevice = find_raw_device("/dev/disk", devicePath, sizeof(devicePath));

	if (sDevice < 0) {
		report("mmap_cut_wired_test: no readable raw disk device found\n");
		return 1;
	}

	report("mmap_cut_wired_test: start, %d s, device %s (%lld MB), %d readers x %d MB, "
		"read pause %lld us, hold after %d s, %d shared-mutex threads\n",
		seconds, devicePath, (long long)(sDeviceSize >> 20), READERS,
		CHUNK_SIZE >> 20, (long long)sReadPause, sHoldAfter, sMutexThreads);
	int64_t mutexCounterTotal = 0;
	int64_t mutexLocksTotal = 0;

	bigtime_t start = system_time();
	bigtime_t end = start + (bigtime_t)seconds * 1000000;
	pthread_t reporterThread;
	pthread_create(&reporterThread, NULL, reporter, &start);

	while (system_time() < end) {
		void* address = NULL;
		area_id area = create_area("mmap_cut_wired_test", &address, B_ANY_ADDRESS,
			AREA_SIZE, B_NO_LOCK, B_READ_AREA | B_WRITE_AREA);
		if (area < 0) {
			report("mmap_cut_wired_test: create_area: %s\n", strerror(area));
			return 1;
		}
		sArea = (uint8_t*)address;

		sRunning = 1;
		pthread_t threads[READERS];
		for (int i = 0; i < READERS; i++)
			pthread_create(&threads[i], NULL, reader, (void*)(intptr_t)i);

		pthread_t mutexThreads[16];
		if (sMutexThreads > 0) {
			uint8_t* page = sArea + AREA_SIZE - READERS * CHUNK_SIZE
				- B_PAGE_SIZE;
			sMutex = (pthread_mutex_t*)page;
			sMutexCounter = (volatile int64_t*)(page + 256);
			*sMutexCounter = 0;
			pthread_mutexattr_t attr;
			pthread_mutexattr_init(&attr);
			pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
			if (pthread_mutex_init(sMutex, &attr) != 0) {
				report("mmap_cut_wired_test: pthread_mutex_init failed\n");
				return 1;
			}
			pthread_mutexattr_destroy(&attr);
			for (int i = 0; i < sMutexThreads; i++)
				pthread_create(&mutexThreads[i], NULL, mutex_locker, NULL);
		}

		// Give the readers time to get their first I/O going, then cut
		// single pages out of the middle of the area, below their buffers,
		// so that each cut splits the area the buffers are in.
		snooze(2000);
		for (size_t offset = CUT_STEP; offset < CUT_LIMIT && system_time() < end;
				offset += CUT_STEP) {
			sUnmapSince = system_time();
			int result = munmap(sArea + offset, B_PAGE_SIZE);
			bigtime_t took = system_time() - sUnmapSince;
			sUnmapSince = 0;
			if (took > sMaxUnmap)
				sMaxUnmap = took;
			if (took > 1000000)
				sSlowUnmaps++;
			atomic_add64((int64*)(result == 0 ? &sCuts : &sCutErrors), 1);
			snooze(200);
		}

		sRunning = 0;
		for (int i = 0; i < READERS; i++)
			pthread_join(threads[i], NULL);

		if (sMutexThreads > 0) {
			int64_t roundLocks = 0;
			for (int i = 0; i < sMutexThreads; i++) {
				void* locks;
				pthread_join(mutexThreads[i], &locks);
				roundLocks += (intptr_t)locks;
			}
			// the counter next to the mutex must match the lock count
			if (*sMutexCounter != roundLocks) {
				report("mmap_cut_wired_test: mutex counter %lld != %lld locks\n",
					(long long)*sMutexCounter, (long long)roundLocks);
				atomic_add64((int64*)&sMutexErrors, 1);
			}
			mutexCounterTotal += *sMutexCounter;
			mutexLocksTotal += roundLocks;
			pthread_mutex_destroy(sMutex);
		}

		// The area is now many pieces; drop them all.
		munmap(sArea, AREA_SIZE);
		atomic_add64((int64*)&sRounds, 1);
	}

	sDone = 1;

	report("mmap_cut_wired_test: done after %d s without a panic: %lld rounds, %lld cuts "
		"(%lld failed), %lld reads (%lld failed), max munmap() %lld ms, "
		"%lld over 1 s, %lld mutex locks (%lld waited), counter %lld, "
		"%lld mutex errors\n",
		seconds, (long long)sRounds, (long long)sCuts, (long long)sCutErrors,
		(long long)sReads, (long long)sReadErrors,
		(long long)(sMaxUnmap / 1000), (long long)sSlowUnmaps,
		(long long)mutexLocksTotal, (long long)sMutexWaits,
		(long long)mutexCounterTotal,
		(long long)sMutexErrors);
	return 0;
}
