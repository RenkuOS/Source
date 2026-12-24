/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Attribute writes on BFS while the volume's device is over its modified
	page quota.

	BFS writes the data of an attribute that does not fit into the inode
	through the file cache, inside a transaction. The file cache used to make
	that write wait until the page writer had the device's modified pages
	under the quota, while the transaction held the write lock of inodes whose
	pages the page writer had to write to get there: of the file the
	attribute belongs to (locked when its attribute directory is created, or
	by a rename), or of the new attribute itself. The page writer waited for
	that lock, the writer for the page writer, and everything else on the
	volume, sync included, for the journal the writer held.

	The quota is what the page writer is estimated to write in three seconds.
	A write() waits for it, so it takes something else to get a device over
	it: a process unmaps a shared mapping of a file with modified pages.
	Those become the device's modified pages at once, and stay so for as long
	as that process needs to write them back. Meanwhile, each of the test's
	threads makes one call on a file of its own:
	  data    add a 3000 byte attribute, which creates the file's attribute
	          directory. A page was written to the file before.
	  rename  give the file, whose inode is full of attributes, a longer
	          name, which moves an attribute into a file. A page was written
	          to the file before.
	  large   add an attribute of four times the quota
	and when the calls have returned, a write to a regular file has to wait:
	otherwise the device was not over its quota, and the round says nothing.
	Neither does it if the calls returned when most of the flood had been
	written back. What the calls read and write on the disk themselves
	queues behind the flood, so that is 16 runs of the page writer long.

	In "data" and "rename", the page writer got stuck at the file's page,
	with the run of pages it had collected, 256 at most. So the wait never
	ended on a device with a quota below that, one that writes less than
	340 KiB/s. On a faster one, these variants are inconclusive. In "large",
	the page writer got stuck at the attribute's own pages, and the call that
	kept adding to them waited at any speed.

	Every call has a deadline far beyond what writing back all pages takes.
	A call that does not return by then is reported, and the test fails.
	A signal ends the wait, though, and the call is made again or fails. So
	the process above is not a child of the test: its SIGCHLD would do that.

	QEMU's "-drive ...,throttling.bps-write=204800" on the disk of the test
	volume makes a device that is slow enough.

	bfs_attr_write_quota_test DIRECTORY [VARIANT [ROUNDS [THREADS]]]
	DIRECTORY is on a BFS volume with 300 MiB free, on a device of its own.
	VARIANT is one of the above, or "all". Each variant is run ROUNDS (2)
	times, by THREADS (2) threads: the first one to get the journal is the
	one that hung, and the more there are behind it, the longer the calls
	take when they do not hang.
	Exits with 0 when all calls returned, 1 when one did not, or attribute
	data was wrong, and 2 when the test could not run, or a variant had no
	conclusive round.
*/


#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fs_attr.h>
#include <fs_info.h>
#include <OS.h>
#include <TypeConstants.h>


#define MB (1024 * 1024)
#define MAX_SIZE (64 * MB)
#define MAX_THREADS 16

// a run of the page writer takes this many pages at most
#define PAGE_WRITER_RUN 256
#define QUOTA_SECONDS 3

// The process that unmaps the flood writes it back a run at a time, and the
// page writer takes its own runs from it. What the calls read from and write
// to the disk themselves queues behind those runs: the flood has to last
// several times longer than that takes, for the device to be over its quota
// still when the calls have returned.
#define FLOOD_SIZE (16 * PAGE_WRITER_RUN * B_PAGE_SIZE)

// The page writer measures the device by the time a run of its own takes.
// One request says little about that, on a throttled device in particular:
// QEMU lets a request through when the ones before it are paid for, whatever
// its size. So it gets a run of several, with gaps that keep them apart.
#define CALIBRATION_REQUESTS 16
#define CALIBRATION_REQUEST_SIZE (8 * B_PAGE_SIZE)
#define CALIBRATION_SIZE (CALIBRATION_REQUESTS * CALIBRATION_REQUEST_SIZE)
#define PROBE_SIZE (2 * CALIBRATION_SIZE)

#define SMALL_SIZE 3000

// sizeof(bfs_inode): where the small_data section starts in the inode
#define BFS_INODE_HEADER_SIZE 232
// what a small_data item takes on top of its name and its data
#define SMALL_DATA_OVERHEAD (8 + 3 + 1)
#define FILL_SIZE 300
#define NAME_GROWTH 230

// for the calls that prepare a round, which wait for nothing but each other
#define PREPARE_DEADLINE (60 * 1000000LL)

enum variant {
	VARIANT_DATA,
	VARIANT_RENAME,
	VARIANT_LARGE,
	VARIANT_COUNT
};

static const char* const kVariantNames[VARIANT_COUNT]
	= { "data", "rename", "large" };
static const char* kAttribute = "test:quota";

struct caller {
	enum variant	variant;
	int				index;
	pthread_t		thread;
	pthread_mutex_t	lock;
	char			call[B_FILE_NAME_LENGTH + 96];
		// the call the thread is in, if any
	bigtime_t		callStarted;
	bigtime_t		longestCall;
	int32			state;
		// 1: prepared, 2: the call returned, 3: done
	int32			failures;
};

static double sBytesPerSecond;
static uint32 sBlockSize;
static size_t sSize;
	// of the attribute of "large"
static uint8* sData;
	// MAX_SIZE bytes
static uint8 sFill[FILL_SIZE];
static int32 sFlood;
static int32 sGo;
static int32 sProbe;
static int32 sStop;
static int sFloodFile = -1;
static pid_t sFloodProcess = -1;
static int sProbeFile = -1;

static void
die(const char* what)
{
	printf("%s: %s\n", what, strerror(errno));
	exit(2);
}


static void
fill(uint8* buffer, size_t size, uint32 seed)
{
	for (size_t i = 0; i < size; i++) {
		seed = seed * 1664525 + 1013904223;
		buffer[i] = seed >> 24;
	}
}


static void
enter_call(struct caller* caller, const char* format, ...)
{
	va_list args;
	va_start(args, format);
	pthread_mutex_lock(&caller->lock);
	vsnprintf(caller->call, sizeof(caller->call), format, args);
	caller->callStarted = system_time();
	pthread_mutex_unlock(&caller->lock);
	va_end(args);
}


static void
leave_call(struct caller* caller, bool failed)
{
	int error = errno;
	pthread_mutex_lock(&caller->lock);
	bigtime_t duration = system_time() - caller->callStarted;
	if (duration > caller->longestCall)
		caller->longestCall = duration;
	if (failed) {
		printf("FAIL: %s: %s\n", caller->call, strerror(error));
		caller->failures++;
	}
	caller->call[0] = '\0';
	pthread_mutex_unlock(&caller->lock);
}


/*!	Reports the calls that have not returned, if one of them has been running
	for longer than \a deadline, and returns their number.
*/
static int
report_late_calls(struct caller* callers, int count, bigtime_t deadline)
{
	int late = 0;
	bigtime_t now = system_time();
	for (int i = 0; i < count; i++) {
		pthread_mutex_lock(&callers[i].lock);
		if (callers[i].call[0] != '\0'
			&& now - callers[i].callStarted > deadline) {
			late++;
		}
		pthread_mutex_unlock(&callers[i].lock);
	}
	if (late == 0)
		return 0;

	int pending = 0;
	for (int i = 0; i < count; i++) {
		pthread_mutex_lock(&callers[i].lock);
		if (callers[i].call[0] != '\0') {
			printf("FAIL: %s: thread %d: %s has not returned after %.1f s\n",
				kVariantNames[callers[i].variant], i, callers[i].call,
				(now - callers[i].callStarted) / 1e6);
			pending++;
		}
		pthread_mutex_unlock(&callers[i].lock);
	}
	return pending;
}


static void
check_attribute(struct caller* caller, int fd, const char* path,
	const char* name, const uint8* expected, size_t size)
{
	uint8* buffer = (uint8*)malloc(size + 1);
	if (buffer == NULL)
		die("malloc");

	enter_call(caller, "fs_read_attr(\"%.40s\", \"%s\")", path, name);
	ssize_t bytesRead = fs_read_attr(fd, name, B_RAW_TYPE, 0, buffer,
		size + 1);
	leave_call(caller, bytesRead < 0);

	if (bytesRead >= 0
		&& (bytesRead != (ssize_t)size
			|| memcmp(buffer, expected, size) != 0)) {
		printf("FAIL: attribute \"%s\" of \"%.40s\": read %zd of %zu bytes, "
			"or other data\n", name, path, bytesRead, size);
		caller->failures++;
	}
	free(buffer);
}


static int
create_file(struct caller* caller, const char* path)
{
	enter_call(caller, "open(\"%s\", O_CREAT)", path);
	int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
	leave_call(caller, fd < 0);
	if (fd < 0)
		exit(2);
	return fd;
}


static void
remove_file(struct caller* caller, int fd, const char* path)
{
	close(fd);
	enter_call(caller, "unlink(\"%.40s\")", path);
	int result = unlink(path);
	leave_call(caller, result != 0);
}


/*!	Fills the small_data section of the file's inode with attributes, so that
	a name that is NAME_GROWTH bytes longer needs one of them moved out.
*/
static void
fill_inode(struct caller* caller, int fd, const char* path)
{
	int32 available = sBlockSize - BFS_INODE_HEADER_SIZE
		- (SMALL_DATA_OVERHEAD + 1 + strlen(path))
		- 8;
			// the item that ends the section

	for (int32 i = 0; available >= 40; i++) {
		char name[16];
		snprintf(name, sizeof(name), "f:%d", (int)i);
		int32 overhead = SMALL_DATA_OVERHEAD + strlen(name);
		int32 size = FILL_SIZE;
		if (available < overhead + size) {
			// leave less than the name will grow by
			if (available < NAME_GROWTH / 2)
				break;
			size = available - overhead - 32;
		}
		enter_call(caller, "fs_write_attr(\"%s\", \"%s\", %d bytes)", path,
			name, (int)size);
		ssize_t written = fs_write_attr(fd, name, B_RAW_TYPE, 0, sFill, size);
		leave_call(caller, written != size);
		available -= overhead + size;
	}
}


/*!	Makes the call of the caller's variant on a file of its own. */
static void*
caller_thread(void* _caller)
{
	struct caller* caller = (struct caller*)_caller;
	enum variant variant = caller->variant;
	char path[B_FILE_NAME_LENGTH];
	char newPath[B_FILE_NAME_LENGTH];
	ssize_t written;

	snprintf(path, sizeof(path), "%s-%d", kVariantNames[variant],
		caller->index);
	int fd = create_file(caller, path);

	if (variant == VARIANT_RENAME)
		fill_inode(caller, fd, path);
	if (variant == VARIANT_DATA || variant == VARIANT_RENAME) {
		// the page that the page writer needs the file's lock for
		enter_call(caller, "write(\"%s\", %d bytes)", path, (int)B_PAGE_SIZE);
		written = write(fd, sData, B_PAGE_SIZE);
		leave_call(caller, written != B_PAGE_SIZE);
	}

	atomic_set(&caller->state, 1);
	while (atomic_get(&sGo) == 0)
		snooze(1000);

	switch (variant) {
		case VARIANT_DATA:
			enter_call(caller, "fs_write_attr(\"%s\", %d bytes)", path,
				SMALL_SIZE);
			written = fs_write_attr(fd, kAttribute, B_RAW_TYPE, 0, sData,
				SMALL_SIZE);
			leave_call(caller, written != SMALL_SIZE);
			break;

		case VARIANT_RENAME:
		{
			size_t length = strlen(path);
			memcpy(newPath, path, length);
			memset(newPath + length, 'x', NAME_GROWTH);
			newPath[length + NAME_GROWTH] = '\0';

			enter_call(caller, "rename(\"%s\", %d characters longer)", path,
				NAME_GROWTH);
			int result = rename(path, newPath);
			leave_call(caller, result != 0);
			if (result == 0)
				strcpy(path, newPath);
			break;
		}

		case VARIANT_LARGE:
			enter_call(caller, "fs_write_attr(\"%s\", %zu bytes)", path,
				sSize);
			written = fs_write_attr(fd, kAttribute, B_RAW_TYPE, 0, sData,
				sSize);
			leave_call(caller, written != (ssize_t)sSize);
			break;

		default:
			break;
	}

	// The main thread looks at the device before the files go.
	atomic_set(&caller->state, 2);
	while (atomic_get(&sStop) == 0)
		snooze(1000);

	switch (variant) {
		case VARIANT_DATA:
			check_attribute(caller, fd, path, kAttribute, sData, SMALL_SIZE);
			break;
		case VARIANT_RENAME:
			// the attributes that filled the inode, wherever they are now
			check_attribute(caller, fd, path, "f:0", sFill, FILL_SIZE);
			check_attribute(caller, fd, path, "f:1", sFill, FILL_SIZE);
			break;
		default:
			check_attribute(caller, fd, path, kAttribute, sData, sSize);
			break;
	}

	remove_file(caller, fd, path);
	atomic_set(&caller->state, 3);
	return NULL;
}


struct flood {
	pid_t		process;
	int			go;
	int			done;
	bigtime_t	duration;
};


/*!	Starts the process that will flood the device: it maps the flood file
	and modifies all its pages, which get to the device's modified queue
	when the process unmaps them. The process then writes them back, which
	takes a while, and only it can do nothing else in that time.
	It is the child of a child that has exited: the SIGCHLD of a child of
	ours would interrupt the wait for the quota in every thread of the test,
	and end the hang that the test is looking for.
*/
static void
prepare_flood(struct flood* flood)
{
	int ready[2];
	int go[2];
	int done[2];
	if (pipe(ready) != 0 || pipe(go) != 0 || pipe(done) != 0)
		die("pipe");

	pid_t child = fork();
	if (child < 0)
		die("fork");

	char byte = 0;
	if (child == 0) {
		pid_t process = fork();
		if (process != 0)
			_exit(process < 0 ? 1 : 0);

		close(ready[0]);
		close(go[1]);
		close(done[0]);
		uint8* address = (uint8*)mmap(NULL, FLOOD_SIZE,
			PROT_READ | PROT_WRITE, MAP_SHARED, sFloodFile, 0);
		if (address == MAP_FAILED)
			die("mmap");
		for (size_t i = 0; i < FLOOD_SIZE; i += B_PAGE_SIZE)
			address[i]++;

		process = getpid();
		if (write(ready[1], &process, sizeof(process)) != sizeof(process)
			|| read(go[0], &byte, 1) != 1) {
			_exit(1);
		}
		munmap(address, FLOOD_SIZE);
		_exit(0);
			// closes done[1], which is how the test learns of it
	}

	close(ready[1]);
	close(go[0]);
	close(done[1]);
	int status;
	if (waitpid(child, &status, 0) != child || status != 0
		|| read(ready[0], &flood->process, sizeof(flood->process))
			!= sizeof(flood->process)) {
		die("the flood process");
	}
	close(ready[0]);
	flood->go = go[1];
	flood->done = done[0];
	sFloodProcess = flood->process;
}


static void*
flood_thread(void* _flood)
{
	struct flood* flood = (struct flood*)_flood;
	while (atomic_get(&sFlood) == 0)
		snooze(1000);

	char byte = 0;
	bigtime_t start = system_time();
	if (write(flood->go, &byte, 1) != 1)
		die("write (flood)");
	while (read(flood->done, &byte, 1) < 0 && errno == EINTR)
		;
	flood->duration = system_time() - start;

	sFloodProcess = -1;
	close(flood->go);
	close(flood->done);
	return NULL;
}


static void*
probe_thread(void* _returned)
{
	while (atomic_get(&sProbe) == 0)
		snooze(1000);

	// (a signal may interrupt the wait for the quota)
	char byte = 1;
	while (pwrite(sProbeFile, &byte, 1, 0) != 1) {
		if (errno != EINTR)
			die("pwrite (probe)");
	}
	atomic_set((int32*)_returned, 1);
	return NULL;
}


static void
start_callers(struct caller* callers, int count, enum variant variant)
{
	memset(callers, 0, sizeof(struct caller) * count);
	atomic_set(&sFlood, 0);
	atomic_set(&sGo, 0);
	atomic_set(&sProbe, 0);
	atomic_set(&sStop, 0);
	for (int i = 0; i < count; i++) {
		callers[i].variant = variant;
		callers[i].index = i;
		pthread_mutex_init(&callers[i].lock, NULL);
		if (pthread_create(&callers[i].thread, NULL, caller_thread,
				&callers[i]) != 0) {
			die("pthread_create");
		}
	}
}


static bool
all_done(struct caller* callers, int count, int32 state)
{
	for (int i = 0; i < count; i++) {
		if (atomic_get(&callers[i].state) < state)
			return false;
	}
	return true;
}


/*!	Waits until all callers have reached \a state. Ends the test when a call
	is late.
*/
static void
wait_for_callers(struct caller* callers, int count, int32 state,
	bigtime_t deadline)
{
	while (!all_done(callers, count, state)) {
		snooze(20000);
		int pending = report_late_calls(callers, count, deadline);
		if (pending == 0)
			continue;

		printf("FAIL: %s: %d call%s had not returned at the deadline of "
			"%.0f s\n", kVariantNames[callers[0].variant], pending,
			pending == 1 ? "" : "s", deadline / 1e6);
		fflush(stdout);

		// The threads cannot be joined. Ending the team interrupts their
		// wait, which lets the kernel release what they hold.
		if (sFloodProcess >= 0)
			kill(sFloodProcess, SIGKILL);
		_exit(1);
	}
}


/*!	Has the page writer write some pages at its own pace, and nothing else
	going on: the quota follows from how long its last run took per page.
	After a run that shared the device with someone else, or had to wait for
	a lock, it can be anything.
*/
static void
calibrate_page_writer()
{
	for (int i = 0; i < CALIBRATION_REQUESTS; i++) {
		if (pwrite(sProbeFile, sData, CALIBRATION_REQUEST_SIZE,
				(off_t)i * 2 * CALIBRATION_REQUEST_SIZE)
					!= CALIBRATION_REQUEST_SIZE) {
			die("pwrite (calibration)");
		}
	}

	// It starts within three seconds.
	snooze((bigtime_t)((QUOTA_SECONDS + 1) * 1e6
		+ 2.0 * CALIBRATION_SIZE / sBytesPerSecond * 1e6));
}


/*!	Runs one round of a variant. Returns the test's exit status for it. */
static int
run(enum variant variant, int threadCount)
{
	struct caller callers[MAX_THREADS];
	const char* name = kVariantNames[variant];
	bool ownPages = variant == VARIANT_LARGE;

	calibrate_page_writer();

	// twice the time that writing back all modified pages takes
	size_t modifiedSize = FLOOD_SIZE + (ownPages ? threadCount * sSize : 0);
	bigtime_t deadline = (bigtime_t)(2.0 * modifiedSize / sBytesPerSecond
		* 1000000) + 30 * 1000000LL;

	struct flood flood = {};
	prepare_flood(&flood);

	start_callers(callers, threadCount, variant);
	int32 probeReturned = 0;
	pthread_t floodThread;
	pthread_t probe;
	if (pthread_create(&floodThread, NULL, flood_thread, &flood) != 0
		|| pthread_create(&probe, NULL, probe_thread, &probeReturned) != 0) {
		die("pthread_create");
	}
	wait_for_callers(callers, threadCount, 1, PREPARE_DEADLINE);

	// The callers go when the pages have been unmapped. They have to be the
	// first to wait for the quota: that wakes the page writer, which must
	// find their files locked.
	atomic_set(&sFlood, 1);
	snooze(100000);

	bigtime_t start = system_time();
	atomic_set(&sGo, 1);
	wait_for_callers(callers, threadCount, 2, deadline);
	bigtime_t callsReturned = system_time();

	// Is the device over the quota now? Then a regular write waits, until
	// the flood has been written back.
	atomic_set(&sProbe, 1);
	bigtime_t probeWait = 0;
	while (atomic_get(&probeReturned) == 0 && probeWait < 1000000) {
		snooze(20000);
		probeWait = system_time() - callsReturned;
	}
	bool overQuota = atomic_get(&probeReturned) == 0;

	atomic_set(&sStop, 1);
	wait_for_callers(callers, threadCount, 3, deadline);

	int status = 0;
	for (int i = 0; i < threadCount; i++) {
		pthread_join(callers[i].thread, NULL);
		if (callers[i].failures != 0)
			status = 1;
	}
	pthread_join(floodThread, NULL);
	pthread_join(probe, NULL);
	if (status != 0)
		return status;

	// Writing the flood back showed how fast the device really is. (The
	// first run of pages may have gone through at once.)
	double pagesPerSecond = (FLOOD_SIZE / B_PAGE_SIZE - PAGE_WRITER_RUN) * 1e6
		/ flood.duration;
	printf("%s: %d calls returned after %.3f s, the device wrote %.0f KiB/s\n",
		name, threadCount, (callsReturned - start) / 1e6,
		pagesPerSecond * B_PAGE_SIZE / 1024);
	if (!overQuota) {
		printf("INCONCLUSIVE: %s: a write to a regular file took only %.3f s "
			"then: the device was not over its quota\n", name,
			probeWait / 1e6);
		return 2;
	}
	if (callsReturned - start > flood.duration / 2) {
		printf("INCONCLUSIVE: %s: the calls took more than half the time the "
			"flood took: they may have waited for it\n", name);
		return 2;
	}
	if (!ownPages && pagesPerSecond * QUOTA_SECONDS >= PAGE_WRITER_RUN - 32) {
		printf("INCONCLUSIVE: %s: the device is too fast: a run of the page "
			"writer is within its quota\n", name);
		return 2;
	}
	printf("PASS: %s: the device was over its quota\n", name);
	return 0;
}


int
main(int argc, char** argv)
{
	if (argc < 2) {
		printf("usage: %s DIRECTORY [VARIANT [ROUNDS [THREADS]]]\n", argv[0]);
		return 2;
	}
	if (chdir(argv[1]) != 0)
		die(argv[1]);

	int first = 0;
	int last = VARIANT_COUNT - 1;
	if (argc > 2 && strcmp(argv[2], "all") != 0) {
		for (first = 0; first < VARIANT_COUNT; first++) {
			if (strcmp(argv[2], kVariantNames[first]) == 0)
				break;
		}
		if (first == VARIANT_COUNT) {
			printf("unknown variant \"%s\"\n", argv[2]);
			return 2;
		}
		last = first;
	}
	int rounds = argc > 3 ? atoi(argv[3]) : 2;
	int threadCount = argc > 4 ? atoi(argv[4]) : 2;
	if (rounds < 1 || threadCount < 1 || threadCount > MAX_THREADS) {
		printf("invalid number of rounds or threads\n");
		return 2;
	}
	setvbuf(stdout, NULL, _IOLBF, 0);

	struct stat st;
	fs_info info;
	if (stat(".", &st) != 0 || fs_stat_dev(st.st_dev, &info) != 0)
		die("fs_stat_dev");
	if (strcmp(info.fsh_name, "bfs") != 0) {
		printf("\"%s\" is on %s, not on BFS\n", argv[1], info.fsh_name);
		return 2;
	}
	sBlockSize = info.block_size;

	sData = (uint8*)malloc(MAX_SIZE);
	if (sData == NULL)
		die("malloc");
	fill(sData, MAX_SIZE, 1);
	fill(sFill, sizeof(sFill), 99);

	// The file whose mapping floods the device. Writing it also shows how
	// fast the device is, and lets the page writer measure it.
	sFloodFile = open("flood", O_CREAT | O_RDWR | O_TRUNC, 0600);
	sProbeFile = open("probe", O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (sFloodFile < 0 || sProbeFile < 0)
		die("open");
	if (write(sProbeFile, sData, PROBE_SIZE) != PROBE_SIZE
		|| fsync(sProbeFile) != 0) {
		die("writing the probe file");
	}
	bigtime_t start = system_time();
	const size_t kChunkSize = FLOOD_SIZE / 16;
	for (size_t done = 0; done < FLOOD_SIZE; done += kChunkSize) {
		if (write(sFloodFile, sData + done, kChunkSize) != (ssize_t)kChunkSize
			|| fsync(sFloodFile) != 0) {
			die("writing the flood file");
		}
	}
	sBytesPerSecond = FLOOD_SIZE * 1e6 / (system_time() - start);

	// four times the quota
	size_t quota = (size_t)(sBytesPerSecond * QUOTA_SECONDS);
	sSize = (4 * quota + MB - 1) / MB * MB;
	if (sSize > MAX_SIZE)
		sSize = MAX_SIZE;
	printf("device writes %.0f KiB/s, modified page quota about %zu KiB\n",
		sBytesPerSecond / 1024, quota / 1024);

	int status = 0;
	for (int variant = first; variant <= last; variant++) {
		// one conclusive round will do, but none may fail
		int variantStatus = 2;
		for (int round = 0; round < rounds; round++) {
			int result = run((enum variant)variant, threadCount);
			if (result == 1 || variantStatus == 2)
				variantStatus = result;
		}
		if (variantStatus == 1 || status == 0)
			status = variantStatus;
	}

	close(sFloodFile);
	close(sProbeFile);
	unlink("flood");
	unlink("probe");
	printf("%s\n", status == 0 ? "all passed"
		: status == 1 ? "FAILED" : "inconclusive");
	return status;
}
